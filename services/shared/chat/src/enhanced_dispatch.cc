// Enhanced (MySQL) build packet dispatch and runtime state: extracted from
// main_enhanced.cc so the entry only wires runtime options and lifecycle.
// DistributedChatState and the packet/history handlers live here; main() in
// main_enhanced.cc owns assembly. chat_enhanced_session_tests drives these
// directly by including main_enhanced.cc (main renamed).
#include "enhanced_dispatch.h"

// Enhanced Distributed Chat Service with Hybrid Message Store
// Features: Redis+MySQL dual-write, message delivery tracking, pagination

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <atomic>
#include <functional>
#include <random>

#include <asio.hpp>

#include "hybrid_message_store.h"
#include "chat_rate_limiter.h"
#include "channel_pacer.h"
#include "chat_validation.h"
#include "delivery_ack_manager.h"
#include "history_compression.h"
#include "delivery_prefs.h"
#include "friend_graph.h"
#include "repeat_guard.h"
#include "inject_consumer.h"
#include "inject_idempotency.h"
#include "login_token_verifier.h"
#include "message_delivery_tracker.h"
#include "group_expiry_sweeper.h"
#include "group_handlers.h"
#include "history_retention_sweeper.h"
#include "message_edit_manager.h"
#include "message_handlers.h"
#include "message_migration_worker.h"
#include "network/device_presence.h"
#include "npc_uplink.h"
#include "paginated_history_retriever.h"
#include "player_directory.h"
#include "push_bridge.h"
#include "word_filter.h"
#include "word_filter_push.h"

#include "common/metrics.h"
#include "common/metrics_http_server.h"
#include "common/crash_handler.h"

#include "network/chat_peer_hub.h"
#include "network/chat_peer_link.h"
#include "network/server_gateway_peer.h"
#include "distributed_dispatch.h"
#include "distributed_runtime.h"
#include "logger.h"
#include "network/message_router.h"
#include "network/notification_client.h"
#include "network/protobuf_framing.h"
#include "network/redis_client.h"
#include "network/session.h"
#include "network/session_registry.h"
#include "network/tcp_server.h"
#include "network/websocket_server.h"
#include "proto/auth.pb.h"
#include "proto/chat.pb.h"
#include "proto/common.pb.h"
#include "proto/game_server_gateway.pb.h"
#include "runtime_utils.h"

namespace chirp::chat::enhanced {


using chirp::chat::HybridMessageStore;
using chirp::chat::MessageDeliveryTracker;
using chirp::chat::MessageMigrationWorker;
using chirp::chat::PaginatedHistoryRetriever;
using chirp::chat::MessageStoreConfig;
using chirp::common::Logger;

namespace {
/// @brief Tell a session it was displaced and close it (same contract as the
/// basic build's KickSession).
void KickSession(const std::shared_ptr<chirp::network::Session>& session,
                 const std::string& reason) {
  chirp::auth::KickNotify kick;
  kick.set_reason(reason.empty() ? "kicked" : reason);

  chirp::gateway::Packet pkt;
  pkt.set_msg_id(chirp::gateway::KICK_NOTIFY);
  pkt.set_sequence(0);
  pkt.set_body(kick.SerializeAsString());

  auto framed = chirp::network::ProtobufFraming::Encode(pkt);
  session->SendAndClose(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
}

// All live sessions of a user whose connection has not half-closed - the
// healthy delivery targets across every device. Empty means the user has no
// connection worth writing to right now.
}  // namespace

std::vector<std::shared_ptr<chirp::network::Session>> HealthyLocalSessions(
    const std::shared_ptr<DistributedChatState>& state, const std::string& user_id) {
  std::vector<std::shared_ptr<chirp::network::Session>> healthy;
  for (const auto& recv : chirp::network::GetUserSessions(state->registry, user_id)) {
    if (!recv->PeerHalfClosed()) {
      healthy.push_back(recv);
    }
  }
  return healthy;
}

// Holds a delivery until MESSAGE_ACK when any target device declared the
// ack capability. Track is idempotent per delivery subject (delivery_id, or
// message_id for the first/live delivery), so one capable device is enough;
// the ack may arrive over a different one. Returns whether the delivery is
// now held for an ack. slot is the offline bucket a timed-out requeue lands
// in: online fanout (user-level semantics of "any endpoint accepting counts
// as delivered") requeues to the default shared bucket; a login refill's
// claiming endpoint records its own slot.
bool TrackAckIfCapable(chirp::chat::DeliveryAckManager* acks,
                       const std::vector<std::shared_ptr<chirp::network::Session>>& sessions,
                       const std::string& message_id,
                       const std::string& delivery_id,
                       const std::string& receiver_id,
                       const std::string& slot,
                       const std::string& payload) {
  if (!acks) {
    return false;
  }
  for (const auto& recv : sessions) {
    if (acks->IsCapable(recv.get())) {
      acks->Track(message_id, delivery_id, receiver_id, slot, payload);
      return true;
    }
  }
  return false;
}

/// @brief Convert a protocol ChatMessage into the store's MessageData.
chirp::chat::MessageData ToMessageData(const chirp::chat::ChatMessage& msg) {
  chirp::chat::MessageData data;
  data.message_id = msg.message_id();
  data.sender_id = msg.sender_id();
  data.receiver_id = msg.receiver_id();
  data.channel_id = msg.channel_id();
  data.channel_type = msg.channel_type();
  data.msg_type = msg.msg_type();
  data.content = msg.content();
  data.timestamp = msg.timestamp();
  data.reply_to_message_id = msg.reply_to_message_id();
  data.metadata = msg.metadata();
  data.sender_kind = static_cast<int>(msg.sender_kind());
  data.created_at = chirp::chat::runtime::NowMs();
  return data;
}

/// @brief Handle send message with hybrid storage
void HandleSendMessage(const chirp::chat::SendMessageRequest& req,
                      const std::shared_ptr<chirp::network::Session>& sender_session,
                      const std::shared_ptr<DistributedChatState>& state,
                      const std::shared_ptr<HybridMessageStore>& store,
                      const std::shared_ptr<MessageDeliveryTracker>& delivery_tracker,
                      chirp::chat::DeliveryAckManager* acks,
                      const chirp::chat::DeliveryPrefs* delivery_prefs,
                      const std::shared_ptr<chirp::network::MessageRouter>& router,
                      chirp::network::ServerGatewayPeer* hub_peer,
                      const std::string& npc_service_id,
                      const std::string& npc_prefix,
                      chirp::network::ChatPeerLink* spoke_link,
                      const std::string& spoke_game_id,
                      chirp::chat::MessageEditHandlers* edit_handlers,
                      chirp::chat::PlayerDirectory* directory,
                      chirp::network::ChatPeerHub* hub,
                      chirp::chat::GroupHandlers* group_handlers,
                      chirp::chat::ReactionHandlers* reaction_handlers,
                      chirp::chat::FriendGraph* friend_graph,
                      int64_t seq) {
  chirp::chat::ChatMessage msg;
  msg.set_message_id(chirp::chat::runtime::GenerateMessageId());
  msg.set_sender_id(req.sender_id());
  msg.set_receiver_id(req.receiver_id());
  msg.set_channel_type(req.channel_type());
  msg.set_msg_type(req.msg_type());
  msg.set_content(req.content());
  msg.set_timestamp(chirp::chat::runtime::NowMs());

  std::string channel_id;
  if (req.channel_type() == chirp::chat::PRIVATE) {
    if (req.receiver_id().empty()) {
      chirp::chat::SendMessageResponse resp;
      resp.set_code(chirp::common::INVALID_PARAM);
      resp.set_server_timestamp(chirp::chat::runtime::NowMs());
      chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP, seq, resp.SerializeAsString());
      return;
    }
    channel_id = HybridMessageStore::PrivateChannelId(req.sender_id(), req.receiver_id());
  } else {
    // Audit 2026-11-12: '|' is the reserved private-channel separator, so a
    // private-shaped id under a non-private type would land in the very
    // history key the private conversation already occupies (this build keys
    // history by channel id alone) and could then be read back through it.
    if (chirp::chat::LooksLikePrivateChannelId(req.channel_id())) {
      chirp::chat::SendMessageResponse resp;
      resp.set_code(chirp::common::INVALID_PARAM);
      resp.set_server_timestamp(chirp::chat::runtime::NowMs());
      chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP, seq, resp.SerializeAsString());
      return;
    }
    channel_id = req.channel_id();
  }
  msg.set_channel_id(channel_id);

  // Message references (game_chat_features P1): the reply target must exist
  // in the same conversation -- check the Redis hot tier first (synchronous
  // writes make just-sent messages visible), then fall back to the MySQL
  // cold tier. Reject a dangling reference so the client is not left unable
  // to render a summary of the quoted message.
  if (!req.reply_to_message_id().empty() &&
      !store->HasMessage(channel_id, req.reply_to_message_id())) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(chirp::common::INVALID_PARAM);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }
  msg.set_reply_to_message_id(req.reply_to_message_id());

  // Coordinate link (P1 COORD_LINK): metadata is validated at the same
  // layer as the reply target -- coordinates that fail to parse or have an
  // empty map_id reach no storage (the basic form goes through
  // ValidateSendMessageRequest).
  if (const chirp::common::ErrorCode coord_code = chirp::chat::ValidateCoordMetadata(req);
      coord_code != chirp::common::OK) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(coord_code);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }
  // Achievement share (P1 ACHIEVEMENT): same layer and contract as the
  // coordinate/item links -- entries that fail to parse or have an empty
  // achievement_id reach no storage (the basic form goes through
  // ValidateSendMessageRequest).
  if (const chirp::common::ErrorCode achievement_code = chirp::chat::ValidateAchievementMetadata(req);
      achievement_code != chirp::common::OK) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(achievement_code);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }
  // Item link (P0 ITEM_LINK): same layer and contract as the coordinate
  // link -- entries that fail to parse or have an empty item_id reach no
  // storage (the basic form goes through ValidateSendMessageRequest).
  if (const chirp::common::ErrorCode item_code = chirp::chat::ValidateItemMetadata(req);
      item_code != chirp::common::OK) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(item_code);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }
  // Trade status (P1 TRADE_STATUS): same layer and contract as the
  // coordinate/item/achievement links -- entries that fail to parse or have
  // an empty trade_id reach no storage (the basic form goes through
  // ValidateSendMessageRequest).
  if (const chirp::common::ErrorCode trade_code = chirp::chat::ValidateTradeMetadata(req);
      trade_code != chirp::common::OK) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(trade_code);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }
  // Recruit cards (P1 GUILD_RECRUIT/PARTY_RECRUIT): same layer and contract
  // as the trade/achievement links -- entries that fail to parse or have an
  // empty guild_id/party_id reach no storage (the basic form goes through
  // ValidateSendMessageRequest).
  if (const chirp::common::ErrorCode recruit_code = chirp::chat::ValidateRecruitMetadata(req);
      recruit_code != chirp::common::OK) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(recruit_code);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }
  // Skill link (P1 SKILL_LINK): same layer and contract as the recruit
  // cards -- entries that fail to parse or have an empty skill_id reach no
  // storage (the basic form goes through ValidateSendMessageRequest).
  if (const chirp::common::ErrorCode skill_code = chirp::chat::ValidateSkillMetadata(req);
      skill_code != chirp::common::OK) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(skill_code);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }
  msg.set_metadata(req.metadata());

  // Group-channel membership gate (web e2e permission-code contract, same
  // semantics as the basic group branch): when the channel hits the group
  // ledger and the sender is not on the roster, answer AUTH_FAILED and store
  // nothing. Channels outside the ledger (the Redis fanout path) skip this
  // gate -- the distributed form takes over the game plane's self-managed
  // channel fanout, so a blanket rule is wrong. Placed before the mute gate:
  // the mute gate only looks at membership, so non-members are stopped here
  // first.
  if (group_handlers != nullptr && req.channel_type() != chirp::chat::PRIVATE &&
      group_handlers->HasGroup(channel_id) &&
      !group_handlers->IsMember(channel_id, req.sender_id())) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(chirp::common::AUTH_FAILED);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }

  // Group-admin mute (game_chat_features P1, the same gate as basic): before
  // a group-channel send, check the GroupManager ledger; a muted member gets
  // MUTED and the message enters neither Redis nor MySQL. The predicate
  // mirrors the delivery-side group fanout (non-PRIVATE and channel_id
  // present in the ledger) -- channels outside the ledger (the Redis fanout
  // path) and non-members skip this gate.
  if (group_handlers != nullptr && req.channel_type() != chirp::chat::PRIVATE &&
      group_handlers->IsMember(channel_id, req.sender_id()) &&
      group_handlers->IsMuted(channel_id, req.sender_id(),
                              chirp::chat::runtime::NowMs())) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(chirp::common::MUTED);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }

  // Anti-harassment DM gate (game_chat_features P2, 2255-2258, the same gate
  // as basic): when the receiver has DM restrictions enabled, strangers
  // (not friends and no shared group) get DM_RESTRICTED and the message
  // enters neither Redis nor MySQL. Self-sessions and NPC receivers are
  // exempt; the blocklist lives on the delivery side (stronger semantics,
  // silently drops), so both can stack.
  if (req.channel_type() == chirp::chat::PRIVATE &&
      req.sender_id() != req.receiver_id() &&
      !chirp::chat::npc::IsNpcReceiver(npc_prefix, req.receiver_id()) &&
      delivery_prefs != nullptr &&
      delivery_prefs->IsDmRestricted(req.receiver_id()) &&
      !(friend_graph != nullptr &&
        friend_graph->AreFriends(req.receiver_id(), req.sender_id())) &&
      (group_handlers == nullptr ||
       !group_handlers->ShareAnyGroup(req.sender_id(), req.receiver_id()))) {
    chirp::chat::SendMessageResponse resp;
    resp.set_code(chirp::common::DM_RESTRICTED);
    resp.set_server_timestamp(chirp::chat::runtime::NowMs());
    chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP,
                                     seq, resp.SerializeAsString());
    return;
  }

  // Store in hybrid store (Redis + MySQL)
  chirp::chat::MessageData msg_data = ToMessageData(msg);

  // Store asynchronously for better performance. The RESP has already been
  // sent as accepted (OK) by the time this callback fires; retries happened
  // inside the store, so a failure here means the message is
  // accepted-but-not-persisted (hot tier + counter are what remain of it) --
  // Error, not Warn (review P1-3).
  store->StoreMessageAsync(msg_data, [msg](bool success) {
    if (!success) {
      Logger::Instance().Error("Send " + msg.message_id() +
                               " accepted but not persisted after cold-tier retries");
    }
  });

  // Respond to sender
  chirp::chat::SendMessageResponse resp;
  resp.set_code(chirp::common::OK);
  resp.set_message_id(msg.message_id());
  resp.set_server_timestamp(msg.timestamp());
  chirp::chat::runtime::SendPacket(sender_session, chirp::gateway::SEND_MESSAGE_RESP, seq, resp.SerializeAsString());

  // Recall/edit ledger (game_chat_features P0): a DELETE_MESSAGE request
  // carries only message_id, so the channel is looked up from TrackMessage's
  // ledger; RegisterMessage records the sender and content, which both the
  // "not the sender" check and the start of the recall window rely on. Same
  // timing as basic's accept.
  if (edit_handlers != nullptr) {
    edit_handlers->TrackMessage(msg.message_id(), msg.channel_type(), channel_id);
    edit_handlers->RegisterMessage(msg.message_id(), msg.sender_id(), msg.content());
  }
  // Reactions work like recalls: ADD/REMOVE_REACTION requests carry only
  // message_id, so the channel is looked up from the registration made at
  // send time. Same timing as basic's TrackMessage (after acceptance).
  if (reaction_handlers != nullptr) {
    reaction_handlers->TrackMessage(msg.message_id(), msg.channel_type(), channel_id);
  }

  // Track delivery for private messages
  if (req.channel_type() == chirp::chat::PRIVATE && !req.receiver_id().empty()) {
    delivery_tracker->TrackMessage(msg.message_id(), req.receiver_id(),
                                  chirp::chat::runtime::NowMs() + 300000);  // 5 min expiry
  }

  // Route to receiver
  if (req.channel_type() == chirp::chat::PRIVATE) {
    // NPC-addressed private messages bypass player delivery: the receiver is
    // not a user, so there is nothing to route and nothing to queue offline.
    // The utterance is published to the NPC dialog service (fire-and-forget;
    // OK means accepted, not that a reply will come) and the NPC answers
    // through the injection path.
    if (hub_peer != nullptr && !npc_service_id.empty() &&
        chirp::chat::npc::IsNpcReceiver(npc_prefix, req.receiver_id())) {
      hub_peer->SendEventPublish(
          chirp::chat::npc::MakeUtteranceEvent(msg, npc_prefix, npc_service_id),
          [message_id = msg.message_id()](chirp::common::ErrorCode code) {
            if (code != chirp::common::OK) {
              Logger::Instance().Warn(
                  "npc utterance publish failed for message " + message_id +
                  " (code " + std::to_string(static_cast<int>(code)) + ")");
            } else {
              Logger::Instance().Info("npc utterance published for message " + message_id);
            }
          });
      return;
    }

    // One serialization feeds both the router fan-out and the ack pending
    // entry, so a late-ack offline removal matches byte-for-byte.
    const std::string msg_bytes = msg.SerializeAsString();
    const int64_t receivers = router->SendChatMessageCount(req.receiver_id(), msg_bytes,
      [&](const std::string& user_id) -> bool {
        // Blocklist: when the receiver blocked the sender, the message
        // vanishes entirely -- reporting "delivered" stops the caller from
        // enqueueing it offline while nothing is actually delivered to
        // either end (the block state is not exposed).
        if (delivery_prefs->IsUserBlocked(user_id, msg.sender_id())) {
          return true;
        }
        // A receiver whose connections already sent FIN would "consume" the
        // message without ever reading it; report not-delivered so the
        // caller queues it offline.
        auto healthy = HealthyLocalSessions(state, user_id);
        if (healthy.empty()) {
          return false;
        }
        // Ack-capable sessions hold the delivery until MESSAGE_ACK; only
        // legacy sessions keep the write-means-delivered self answer.
        if (!TrackAckIfCapable(acks, healthy, msg.message_id(), msg.delivery_id(),
                               user_id, chirp::chat::kDefaultOfflineSlot,
                               msg_bytes)) {
          delivery_tracker->Acknowledge(msg.message_id(), user_id);
        }
        for (const auto& recv_session : healthy) {
          chirp::chat::runtime::SendChatNotify(recv_session, msg);
        }
        Logger::Instance().Info("Message delivered locally to " + user_id + " (" +
                                std::to_string(healthy.size()) + " session(s))");
        return true;
      });

    // Nobody received it live (offline here, or on another instance with no
    // Redis pub/sub): enqueue an offline copy. AddOfflineMessage falls back
    // to an in-memory queue when Redis is unavailable, so single-node
    // deployments without Redis still refill on login. Enqueue arm: with no
    // online endpoint at all the target is unknown -> the default shared
    // bucket (first login from any endpoint claims it).
    if (receivers <= 0) {
      store->AddOfflineMessage(req.receiver_id(), chirp::chat::kDefaultOfflineSlot,
                               msg_data.SerializeAsString());
      Logger::Instance().Info("Message stored offline for " + req.receiver_id());
    }

    // Friend-DM relay into the game plane (game online status): the recipient's
    // bindings are the in-game assertion, and the per-player switch (default
    // on) gates the relay together with the friend-facing status. Strictly
    // best-effort — the sender above already got OK, so a missing spoke is a
    // logged skip. Blocked pairs die inside the delivery lambda; re-check
    // here so a blocked send never reaches the game plane either. NPC
    // receivers returned long before this point.
    if (directory != nullptr && hub != nullptr &&
        !delivery_prefs->IsUserBlocked(req.receiver_id(), msg.sender_id())) {
      directory->RelayFriendMessage(
          msg.sender_id(), req.receiver_id(), msg.content(),
          /*client_msg_id=*/"",
          [hub](const std::string& game_id) { return hub->service_id_for_game(game_id); },
          [hub](const std::string& service_id,
                const chirp::gateway::PeerInjectMessageNotify& notify) {
            return hub->SendInject(service_id, notify);
          });
    }
  } else {
    // Group conversations (channels inside the GroupManager ledger, the
    // desktop-side GUILD type with channel_id = group id) fan out by member
    // roster: online members get CHAT_MESSAGE_NOTIFY directly, offline
    // members get a queued offline refill (same group-send contract as
    // basic). Channels outside the ledger (game-plane channels such as
    // world/team with no group ledger) keep the existing Redis fanout path,
    // behavior unchanged.
    if (group_handlers != nullptr &&
        group_handlers->IsMember(channel_id, msg.sender_id())) {
      for (const auto& member_id :
           group_handlers->BroadcastGroupMessage(channel_id, msg.sender_id(), msg)) {
        store->AddOfflineMessage(member_id, chirp::chat::kDefaultOfflineSlot,
                                 msg.SerializeAsString());
      }
    } else {
      router->BroadcastToGroup(channel_id, msg.SerializeAsString());
    }
    // Spoke mode: relay non-private channels up to the app-plane hub.
    // Best-effort by design — an unregistered link drops the uplink and
    // the game plane keeps running.
    if (spoke_link != nullptr && spoke_link->registered()) {
      chirp::gateway::ChannelMessageNotify notify;
      notify.set_game_id(spoke_game_id);
      notify.set_channel_id(req.channel_id());
      *notify.mutable_message() = msg;
      spoke_link->SendChannelMessage(notify);
    }
  }
}


EnhancedRecallRuntime MakeEnhancedRecallRuntime(
    const std::shared_ptr<DistributedChatState>& state,
    const std::shared_ptr<HybridMessageStore>& store,
    const chirp::chat::EditConfig& edit_config,
    chirp::chat::GroupManager* groups) {
  EnhancedRecallRuntime rt;
  rt.edits = std::make_unique<chirp::chat::MessageEditManager>(edit_config);

  chirp::chat::UserNotifier notify =
      [state](const std::string& user_id, chirp::gateway::MsgID msg_id,
              const google::protobuf::Message& body) -> bool {
    const auto sessions = chirp::network::GetUserSessions(state->registry, user_id);
    if (sessions.empty()) {
      return false;
    }
    const std::string payload = body.SerializeAsString();
    for (const auto& session : sessions) {
      chirp::chat::runtime::SendPacket(session, msg_id, 0, payload);
    }
    return true;
  };

  chirp::chat::ChannelMemberResolver members =
      [groups](chirp::chat::ChannelType channel_type, const std::string& channel_id,
               const std::string& exclude_user_id) -> std::vector<std::string> {
    if (channel_type != chirp::chat::PRIVATE) {
      // Group channels (desktop-side GUILD type with channel_id = group id):
      // broadcast by member roster when a group ledger exists; channels
      // outside the ledger (the game plane) return empty.
      std::vector<std::string> out;
      if (groups != nullptr) {
        for (const auto& member : groups->GetMembers(channel_id)) {
          if (member.user_id() != exclude_user_id) {
            out.push_back(member.user_id());
          }
        }
      }
      return out;
    }
    const size_t sep = channel_id.find('|');
    if (sep == std::string::npos || sep == 0 || sep + 1 >= channel_id.size()) {
      return {};
    }
    const std::string left = channel_id.substr(0, sep);
    const std::string right = channel_id.substr(sep + 1);
    const std::string& other = (left == exclude_user_id) ? right : left;
    if (other.empty() || other == exclude_user_id) {
      return {};
    }
    return {other};
  };

  chirp::chat::ChannelModeratorChecker moderator =
      [](chirp::chat::ChannelType, const std::string&, const std::string&) { return false; };

  chirp::chat::OfflineMessagePurger purger =
      [store](const std::string& message_id, const std::string& receiver_id) {
        store->PurgeOfflineByMessageId(receiver_id, message_id);
      };
  chirp::chat::RecallTombstoneMarker marker =
      [store](chirp::chat::ChannelType, const std::string& channel_id,
              const std::string& message_id) {
        store->MarkMessageRecalled(channel_id, message_id);
      };

  rt.handlers = std::make_unique<chirp::chat::MessageEditHandlers>(
      *rt.edits, members, moderator, notify, purger, marker);
  return rt;
}

/// @brief The enhanced dispatch body of DELETE_MESSAGE: runs
/// MessageEditHandlers under the registry's authenticated identity (recall
/// result-code semantics exactly like basic) and sends the response frame
/// back to the requester. Parse failures are rejected by
/// DispatchDistributedPacket with INVALID_PARAM and never reach here.
void HandleDeleteMessage(const chirp::chat::DeleteMessageRequest& req,
                         const std::shared_ptr<chirp::network::Session>& session,
                         const std::shared_ptr<DistributedChatState>& state,
                         chirp::chat::MessageEditHandlers& edit_handlers, int64_t seq) {
  const chirp::chat::DeleteMessageResponse resp =
      edit_handlers.HandleDeleteMessage(req, state->GetUserId(session));
  chirp::chat::runtime::SendPacket(session, chirp::gateway::DELETE_MESSAGE_RESP, seq,
                                   resp.SerializeAsString());
}

/// @brief The enhanced dispatch body for the client-plane opcodes of
/// group/typing/reaction/unread/edit (the TODO 2026-10-02 correction-note
/// backfill items: this batch previously lived only in the basic dispatch
/// table, leaving enhanced-side requests silently hanging). The
/// DispatchDistributedPacket is slot-based; this batch takes no slot and is
/// parsed+handled+replied in place at the same interception point as
/// MARK_READ/WORD_FILTER_FETCH; the per-case result-code contract matches
/// the basic dispatch table (parse failure -> INVALID_PARAM, the typing
/// notify family has no reply frame). The authenticated identity comes from
/// the registry binding (same source as the slot handlers), and all
/// in-group membership/permission decisions live in the shared handlers
/// units. Returning true means the frame was consumed.
bool DispatchClientFeaturePacket(
    const chirp::gateway::Packet& pkt,
    const std::shared_ptr<chirp::network::Session>& session,
    const std::string& authenticated_user, chirp::chat::GroupHandlers* group_handlers,
    chirp::chat::TypingHandlers* typing_handlers,
    chirp::chat::ReactionHandlers* reaction_handlers,
    chirp::chat::ReadReceiptHandlers* receipt_handlers,
    chirp::chat::MessageEditHandlers* edit_handlers,
    chirp::chat::ReportHandlers* report_handlers,
    chirp::chat::DeliveryPrefs* delivery_prefs) {
  switch (pkt.msg_id()) {
    case chirp::gateway::CREATE_GROUP_REQ: {
      chirp::chat::CreateGroupRequest req;
      chirp::chat::CreateGroupResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleCreateGroup(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::CREATE_GROUP_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::JOIN_GROUP_REQ: {
      chirp::chat::JoinGroupRequest req;
      chirp::chat::JoinGroupResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleJoinGroup(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::JOIN_GROUP_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::LEAVE_GROUP_REQ: {
      chirp::chat::LeaveGroupRequest req;
      chirp::chat::LeaveGroupResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleLeaveGroup(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::LEAVE_GROUP_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::KICK_MEMBER_REQ: {
      chirp::chat::KickMemberRequest req;
      chirp::chat::KickMemberResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleKickMember(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::KICK_MEMBER_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::GET_GROUP_INFO_REQ: {
      chirp::chat::GetGroupInfoRequest req;
      chirp::chat::GetGroupInfoResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleGetGroupInfo(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_GROUP_INFO_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::GET_GROUP_MEMBERS_REQ: {
      chirp::chat::GetGroupMembersRequest req;
      chirp::chat::GetGroupMembersResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleGetGroupMembers(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_GROUP_MEMBERS_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::GET_USER_GROUPS_REQ: {
      chirp::chat::GetUserGroupsRequest req;
      chirp::chat::GetUserGroupsResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleGetUserGroups(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_USER_GROUPS_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::INVITE_TO_GROUP_REQ: {
      chirp::chat::InviteToGroupRequest req;
      chirp::chat::InviteToGroupResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleInviteToGroup(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::INVITE_TO_GROUP_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::SET_MEMBER_ALIAS_REQ: {
      chirp::chat::SetMemberAliasRequest req;
      chirp::chat::SetMemberAliasResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleSetMemberAlias(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::SET_MEMBER_ALIAS_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::SET_GROUP_MUTE_REQ: {
      chirp::chat::SetGroupMuteRequest req;
      chirp::chat::SetGroupMuteResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = group_handlers->HandleSetGroupMute(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::SET_GROUP_MUTE_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::SET_DM_RESTRICTION_REQ: {
      // Anti-harassment switch (game_chat_features P2, 2255): set by the
      // user themselves; the effective state is echoed back. A null
      // delivery_prefs is treated as not-installed and rejected (same
      // precedent as report_handlers).
      chirp::chat::SetDmRestrictionRequest req;
      chirp::chat::SetDmRestrictionResponse resp;
      if (delivery_prefs == nullptr) {
        resp.set_code(chirp::common::AUTH_FAILED);
      } else if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else if (authenticated_user.empty()) {
        resp.set_code(chirp::common::AUTH_FAILED);
      } else {
        delivery_prefs->SetDmRestricted(authenticated_user, req.enabled());
        resp.set_code(chirp::common::OK);
        resp.set_enabled(req.enabled());
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::SET_DM_RESTRICTION_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::GET_DM_RESTRICTION_REQ: {
      chirp::chat::GetDmRestrictionResponse resp;
      if (delivery_prefs == nullptr || authenticated_user.empty()) {
        resp.set_code(chirp::common::AUTH_FAILED);
      } else {
        resp.set_code(chirp::common::OK);
        resp.set_enabled(delivery_prefs->IsDmRestricted(authenticated_user));
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_DM_RESTRICTION_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::REPORT_MESSAGE_REQ: {
      // Reporting (game_chat_features P1): the existence check borrows the
      // recall pipeline's edit ledger, with the same result-code contract as
      // the basic dispatch table. A null report_handlers is treated as
      // not-installed and rejected.
      chirp::chat::ReportMessageRequest req;
      chirp::chat::ReportMessageResponse resp;
      if (report_handlers == nullptr) {
        resp.set_code(chirp::common::AUTH_FAILED);
      } else if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = report_handlers->HandleReportMessage(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::REPORT_MESSAGE_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::GET_UNREAD_COUNT_REQ: {
      chirp::chat::GetUnreadCountRequest req;
      chirp::chat::GetUnreadCountResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = receipt_handlers->HandleGetUnreadCount(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_UNREAD_COUNT_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::TYPING_INDICATOR_NOTIFY: {
      // The notify family: no reply frame; parse failures only log a
      // warning (same contract as basic).
      chirp::chat::TypingIndicator req;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        Logger::Instance().Warn("failed to parse TypingIndicator body");
        break;
      }
      typing_handlers->HandleTypingIndicator(req, authenticated_user);
      break;
    }
    case chirp::gateway::GET_TYPING_USERS_REQ: {
      chirp::chat::GetTypingUsersRequest req;
      chirp::chat::GetTypingUsersResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = typing_handlers->HandleGetTypingUsers(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_TYPING_USERS_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::ADD_REACTION_REQ: {
      chirp::chat::AddReactionRequest req;
      chirp::chat::AddReactionResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = reaction_handlers->HandleAddReaction(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::ADD_REACTION_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::REMOVE_REACTION_REQ: {
      chirp::chat::RemoveReactionRequest req;
      chirp::chat::RemoveReactionResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = reaction_handlers->HandleRemoveReaction(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::REMOVE_REACTION_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::GET_REACTIONS_REQ: {
      chirp::chat::GetReactionsRequest req;
      chirp::chat::GetReactionsResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = reaction_handlers->HandleGetReactions(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_REACTIONS_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    case chirp::gateway::EDIT_MESSAGE_REQ: {
      chirp::chat::EditMessageRequest req;
      chirp::chat::EditMessageResponse resp;
      if (!req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size()))) {
        resp.set_code(chirp::common::INVALID_PARAM);
      } else {
        resp = edit_handlers->HandleEditMessage(req, authenticated_user);
      }
      chirp::chat::runtime::SendPacket(session, chirp::gateway::EDIT_MESSAGE_RESP,
                                       pkt.sequence(), resp.SerializeAsString());
      break;
    }
    default:
      return false;
  }
  return true;
}

/// @brief Internal-plane trust gate (parity with the basic build's main.cc):
/// an edge gateway dials in with SERVER_AUTH_REQ carrying the shared service
/// secret, and its per-client pipes then skip the per-IP login limiter (a
/// gateway fans many users out of one source address). Token verification on
/// the LOGIN_REQ that follows is untouched. With no secret configured the
/// frame is ignored - direct entry only, the historical enhanced behavior.
/// Returns true when the frame was consumed (response sent).
bool HandleServerAuth(const chirp::gateway::Packet& pkt,
                      const std::shared_ptr<chirp::network::Session>& session,
                      const std::string& secret,
                      std::unordered_set<const chirp::network::Session*>* trusted) {
  if (secret.empty()) {
    return false;
  }
  chirp::game_server_gateway::ServerAuthRequest auth_req;
  chirp::game_server_gateway::ServerAuthResponse auth_resp;
  auth_resp.set_server_time_ms(chirp::chat::runtime::NowMs());
  if (!auth_req.ParseFromArray(pkt.body().data(), static_cast<int>(pkt.body().size())) ||
      auth_req.secret() != secret) {
    auth_resp.set_code(chirp::common::AUTH_FAILED);
    // Reply-then-close: the gateway pipe must not linger after a rejected
    // secret (the basic build's SendPacketAndClose semantics).
    const auto framed = chirp::network::ProtobufFraming::Encode(
        [&] {
          chirp::gateway::Packet p;
          p.set_msg_id(chirp::gateway::SERVER_AUTH_RESP);
          p.set_sequence(pkt.sequence());
          p.set_body(auth_resp.SerializeAsString());
          return p;
        }());
    session->SendAndClose(std::string(reinterpret_cast<const char*>(framed.data()), framed.size()));
    return true;
  }
  if (trusted != nullptr) {
    trusted->insert(session.get());
  }
  auth_resp.set_code(chirp::common::OK);
  chirp::chat::runtime::SendPacket(session, chirp::gateway::SERVER_AUTH_RESP, pkt.sequence(),
                                   auth_resp.SerializeAsString());
  return true;
}

/// @brief Handle user login
void HandleLogin(const chirp::auth::LoginRequest& req,
                const std::shared_ptr<chirp::network::Session>& session,
                const std::shared_ptr<DistributedChatState>& state,
                const std::shared_ptr<HybridMessageStore>& store,
                const std::shared_ptr<chirp::network::MessageRouter>& router,
                const chirp::common::LoginTokenVerifier* token_verifier,
                chirp::chat::DeliveryAckManager* acks,
                const chirp::chat::DeliveryPrefs* delivery_prefs,
                int64_t seq) {
  std::string user_id;

  // With a shared secret configured, the token must be an HS256 JWT with
  // an exp claim and the user in sub (same contract as the basic build).
  if (token_verifier != nullptr && token_verifier->enabled()) {
    std::string verify_err;
    if (!token_verifier->Verify(req.token(), chirp::chat::runtime::NowMs(),
                                &user_id, &verify_err)) {
      Logger::Instance().Warn("chat login rejected: " + verify_err);
      chirp::auth::LoginResponse deny;
      deny.set_code(chirp::common::AUTH_FAILED);
      deny.set_server_time(chirp::chat::runtime::NowMs());
      chirp::chat::runtime::SendPacket(session, chirp::gateway::LOGIN_RESP, seq,
                                       deny.SerializeAsString());
      return;
    }
  } else {
    // Scaffolding login: treat token as user_id.
    user_id = req.token();
  }

  chirp::auth::LoginResponse resp;
  if (!user_id.empty()) {
    resp.set_code(chirp::common::OK);
    resp.set_user_id(user_id);
    resp.set_session_id(state->instance_id + "_" + std::to_string(chirp::chat::runtime::NowMs()));
    resp.set_kick_previous(true);
    resp.mutable_kick()->set_reason(chirp::network::LoginKickReason(req.platform()));

    // Multi-device online (P0): a re-login on the same (user, platform)
    // displaces the previous
    // session, which gets a KICK_NOTIFY instead of silently rotting; another
    // platform of the same user keeps its session. The initial online-device
    // listing (self excluded) rides in the response, and the user's other
    // devices learn this device came online.
    auto old = state->AddSession(user_id, req.device_id(), resp.session_id(), session,
                                 req.platform(), req.level(), req.supports_gzip());
    if (old && old.get() != session.get()) {
      KickSession(old, chirp::network::LoginKickReason(req.platform()));
    }
    // Slot accounting: a null displaced session means BindAuthenticatedSession
    // added a new (user, platform) slot; a non-null one means the slot was
    // replaced (count unchanged - the old session's later release is a no-op
    // for the gauge). Same-connection relogin keeps the slot, so the single
    // release at disconnect balances the one inc that admitted it.
    if (!old) {
      CHIRP_GAUGE_INC("chirp_chat_sessions");
    }
    CHIRP_COUNTER("chirp_chat_logins_total", 1);
    chirp::network::FillOnlineDevices(state->registry, user_id, &resp, session.get());
    chirp::network::BroadcastDevicePresence(state->registry, user_id, req.platform(),
                                            chirp::network::NormalizeDeviceId(req.device_id()),
                                            /*online=*/true, session.get());

    if (acks && req.supports_message_ack()) {
      acks->MarkCapable(session);
    }

    // Cross-instance deliveries fan to every live local session of the user
    // (one per device) through the registry - the callback outlives any
    // single connection, so it must not capture one.
    router->SubscribeUserChat(user_id, [state, acks, user_id, delivery_prefs](
                                           const std::string& msg_data) {
      chirp::chat::ChatMessage msg;
      if (!msg.ParseFromArray(msg_data.data(), static_cast<int>(msg_data.size()))) {
        return;
      }
      // Blocklist: a user on this instance blocked the sender, so the
      // cross-instance delivery stops here (silent drop, the block state is
      // not exposed).
      if (delivery_prefs->IsUserBlocked(user_id, msg.sender_id())) {
        return;
      }
      auto healthy = HealthyLocalSessions(state, user_id);
      if (healthy.empty()) {
        return;
      }
      // Cross-instance deliveries are tracked like local ones - this
      // instance owns the receiving sessions, so the ack comes back here.
      // First live delivery -> a requeue returns to the default shared bucket.
      TrackAckIfCapable(acks, healthy, msg.message_id(), msg.delivery_id(),
                        user_id, chirp::chat::kDefaultOfflineSlot, msg_data);
      for (const auto& recv : healthy) {
        chirp::chat::runtime::SendChatNotify(recv, msg);
      }
    });

    Logger::Instance().Info("User logged in: " + user_id);
  } else {
    resp.set_code(chirp::common::INVALID_PARAM);
  }
  resp.set_server_time(chirp::chat::runtime::NowMs());

  chirp::chat::runtime::SendPacket(session, chirp::gateway::LOGIN_RESP, seq, resp.SerializeAsString());

  // Deliver offline messages only after the LOGIN_RESP (same order as the
  // basic build): a refill notify sent first would be swallowed by clients
  // that read exactly one frame as "the login response".
  if (!user_id.empty()) {
    // Refill arm (per-device split): pop this endpoint's bucket union the
    // default shared bucket; Track records the claiming endpoint's slot --
    // a timed-out requeue returns to this endpoint's bucket and redelivery
    // is not intercepted by another endpoint's login.
    const std::string refill_slot = chirp::network::NormalizePlatformId(req.platform());
    auto offline_msgs = store->PopOfflineMessages(user_id, refill_slot);
    Logger::Instance().Info("Delivering " + std::to_string(offline_msgs.size()) +
                           " offline messages to " + user_id);
    for (const auto& msg_data : offline_msgs) {
      chirp::chat::ChatMessage msg;
      msg.set_message_id(msg_data.message_id);
      msg.set_sender_id(msg_data.sender_id);
      msg.set_receiver_id(msg_data.receiver_id);
      msg.set_channel_id(msg_data.channel_id);
      msg.set_channel_type(static_cast<chirp::chat::ChannelType>(msg_data.channel_type));
      msg.set_msg_type(static_cast<chirp::chat::MsgType>(msg_data.msg_type));
      msg.set_content(msg_data.content);
      msg.set_timestamp(msg_data.timestamp);
      msg.set_sender_kind(static_cast<chirp::chat::SenderKind>(msg_data.sender_kind));
      msg.set_metadata(msg_data.metadata);
      // Refills are tracked like live deliveries: an unacked refill returns
      // to the offline queue instead of dying with the connection.
      if (acks && acks->IsCapable(session.get())) {
        acks->Track(msg.message_id(), msg.delivery_id(), user_id, refill_slot,
                    msg.SerializeAsString());
      }
      chirp::chat::runtime::SendChatNotify(session, msg);
    }
  }
}

/// @brief Handle get history with pagination. Audit 2026-11-11: the request
/// now runs the same validator as the basic build (login identity,
/// private-channel membership) and the page size is clamped to a sane window,
/// so a hostile limit no longer fans out into an unbounded page.
void HandleGetHistory(const chirp::chat::GetHistoryRequest& req,
                    const std::shared_ptr<chirp::network::Session>& session,
                    const std::shared_ptr<PaginatedHistoryRetriever>& retriever,
                    bool supports_gzip,
                    int64_t seq,
                    const std::string& authenticated_user_id) {
  chirp::chat::GetHistoryResponse resp;
  const chirp::common::ErrorCode validation =
      chirp::chat::ValidateGetHistoryRequest(req, authenticated_user_id);
  if (validation != chirp::common::OK) {
    resp.set_code(validation);
    resp.set_has_more(false);
    chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_HISTORY_RESP, seq,
                                     resp.SerializeAsString());
    return;
  }

  // Same page window as the basic default: non-positive falls back to 50,
  // oversized requests clamp instead of reaching the store raw.
  int32_t limit = req.limit();
  if (limit <= 0) {
    limit = 50;
  }
  constexpr int32_t kMaxHistoryPageSize = 200;
  limit = std::min(limit, kMaxHistoryPageSize);

  std::string channel_id = req.channel_id();

  // The namespace a channel id lives in follows its shape, not the
  // client's channel_type report: a "a|b" id is private storage, so the
  // cold-layer query must be PRIVATE even when the request says otherwise.
  const chirp::chat::ChannelType channel_type =
      chirp::chat::LooksLikePrivateChannelId(channel_id)
          ? chirp::chat::PRIVATE
          : req.channel_type();

  auto page = retriever->GetPageBefore(channel_id, static_cast<int>(channel_type),
                                      req.before_timestamp(), limit);

  resp.set_code(chirp::common::OK);
  resp.set_has_more(page.has_more);

  for (const auto& msg_data : page.messages) {
    chirp::chat::ChatMessage* msg = resp.add_messages();
    msg->set_message_id(msg_data.message_id);
    msg->set_sender_id(msg_data.sender_id);
    msg->set_receiver_id(msg_data.receiver_id);
    msg->set_channel_id(msg_data.channel_id);
    msg->set_channel_type(static_cast<chirp::chat::ChannelType>(msg_data.channel_type));
    msg->set_msg_type(static_cast<chirp::chat::MsgType>(msg_data.msg_type));
    msg->set_content(msg_data.content);
    msg->set_timestamp(msg_data.timestamp);
    msg->set_sender_kind(static_cast<chirp::chat::SenderKind>(msg_data.sender_kind));
    msg->set_reply_to_message_id(msg_data.reply_to_message_id);
    msg->set_is_recalled(msg_data.is_recalled);
    msg->set_metadata(msg_data.metadata);
  }

  // Message compression (game_chat_features P2): sessions that declared
  // supports_gzip at login receive the gzip form; all others keep the
  // plaintext repeated fields unchanged.
  chirp::chat::CompressHistoryResponse(&resp, supports_gzip);
  chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_HISTORY_RESP, seq, resp.SerializeAsString());
}

/// @brief Handle get history V2 with cursor pagination
void HandleGetHistoryV2(const std::string& request_body,
                       const std::shared_ptr<chirp::network::Session>& session,
                       int64_t seq) {
  (void)request_body;

  chirp::chat::GetHistoryResponse resp;
  resp.set_code(chirp::common::INVALID_PARAM);
  resp.set_has_more(false);
  chirp::chat::runtime::SendPacket(session, chirp::gateway::GET_HISTORY_V2_RESP, seq, resp.SerializeAsString());
}

}  // namespace chirp::chat::enhanced
