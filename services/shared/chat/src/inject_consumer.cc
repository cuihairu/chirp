#include "inject_consumer.h"

#include "runtime_utils.h"

namespace chirp::chat {

InjectConsumer::InjectConsumer(InjectHooks hooks, std::shared_ptr<InjectIdempotency> idempotency)
    : hooks_(std::move(hooks)), idempotency_(std::move(idempotency)) {}

InjectOutcome InjectConsumer::HandleInject(
    const chirp::game_server_gateway::InjectMessageNotify& notify) {
  const chirp::game_server_gateway::MessageInjectRequest& req = notify.message();

  InjectOutcome outcome;
  const bool valid_channel_type =
      req.channel_type() >= static_cast<int32_t>(chirp::chat::PRIVATE) &&
      req.channel_type() <= static_cast<int32_t>(chirp::chat::WORLD);
  const bool has_target =
      req.channel_type() == static_cast<int32_t>(chirp::chat::PRIVATE)
          ? !req.receiver_id().empty()
          : !req.channel_id().empty();
  if (req.content().empty() || req.sender_id().empty() ||
      req.sender_kind() == chirp::game_server_gateway::SENDER_UNKNOWN ||
      !valid_channel_type || !has_target) {
    outcome.code = chirp::common::INVALID_PARAM;
    return outcome;
  }

  // inject_id is the contract-level idempotency key (game_server_gateway.proto):
  // when the hub re-delivers the same INJECT_MESSAGE_NOTIFY before receiving
  // the ack, the second arrival returns the message_id persisted on the first
  // attempt instead of persisting/delivering again. An empty inject_id is
  // treated as carrying no idempotency semantics (transparent to legacy game
  // callers) and does not participate in deduplication.
  const std::string& inject_id = req.inject_id();
  if (idempotency_ && !inject_id.empty()) {
    const std::optional<std::string> replay = idempotency_->Lookup(inject_id);
    if (replay) {
      outcome.message_id = *replay;
      return outcome;
    }
  }

  chirp::chat::ChatMessage msg;
  msg.set_message_id(chirp::chat::runtime::GenerateMessageId());
  msg.set_sender_id(req.sender_id());
  msg.set_receiver_id(req.receiver_id());
  msg.set_channel_type(static_cast<chirp::chat::ChannelType>(req.channel_type()));
  msg.set_content(req.content());
  msg.set_timestamp(chirp::chat::runtime::NowMs());
  if (req.channel_type() == static_cast<int32_t>(chirp::chat::PRIVATE)) {
    msg.set_channel_id(hooks_.private_channel_id(req.sender_id(), req.receiver_id()));
  } else {
    msg.set_channel_id(req.channel_id());
  }
  // SenderKind is passed through gateway→chat verbatim per contract: the
  // enum values line up on both sides (gateway UNKNOWN=0 / SYSTEM=1 / NPC=2 /
  // SERVICE=3 ↔ same values in chat), and UNKNOWN was rejected above. The
  // value-domain contract is documented in the SenderKind comments of both
  // chat.proto and game_server_gateway.proto.
  msg.set_sender_kind(static_cast<chirp::chat::SenderKind>(req.sender_kind()));
  // Display-surface metadata is also passed through verbatim (int32 value
  // domain aligned with chat.Priority; same contract as channel_type):
  // priority/ttl_seconds are the two deciding factors for the marquee
  // (URGENT+ttl>0) and the system dialog (HIGH); default 0 = a normal
  // message, transparent to legacy game-side injections. Out-of-enum values
  // fall back to a normal bubble on the client, with no server-side
  // interception (same contract as "no privilege escalation check").
  msg.set_priority(static_cast<chirp::chat::Priority>(req.priority()));
  msg.set_ttl_seconds(req.ttl_seconds());

  hooks_.store_message(msg);

  if (req.channel_type() == static_cast<int32_t>(chirp::chat::PRIVATE)) {
    if (!hooks_.deliver_private(req.receiver_id(), msg)) {
      hooks_.queue_offline(req.receiver_id(), msg);
    }
  } else {
    for (const auto& member_id : hooks_.broadcast_channel(msg.channel_id(), msg)) {
      hooks_.queue_offline(member_id, msg);
    }
  }

  outcome.message_id = msg.message_id();
  if (idempotency_ && !inject_id.empty()) {
    idempotency_->Remember(inject_id, outcome.message_id);
  }
  return outcome;
}

}  // namespace chirp::chat
