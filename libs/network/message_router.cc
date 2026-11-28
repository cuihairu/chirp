#include "message_router.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <set>
#include <asio.hpp>

#include "common/logger.h"

namespace chirp::network {

namespace {

constexpr int kConnectRetryIntervalMs = 5000;
constexpr int kSubscribeTimeoutMs = 5000;

} // namespace

struct MessageRouter::Impl {
  asio::io_context& io;
  std::string host;
  uint16_t port;

  // Redis client (used for publishing)
  std::unique_ptr<RedisClient> publisher;

  // Redis subscriber
  std::unique_ptr<RedisSubscriber> subscriber;

  // Set of subscribed channels
  std::set<std::string> subscribed_channels;

  // Subscription callback map
  std::unordered_map<std::string, SubscribeCallback> subscriptions;

  // Guards the two containers above: mutated on the caller's thread
  // (Subscribe*/Unsubscribe/Stop), read on the subscriber thread (message
  // dispatch, reconnect re-subscribe). Never held across subscriber->()
  // calls: those take the subscriber's sock_mu_ and can re-enter callbacks
  // while holding it, which would invert the lock order and deadlock.
  mutable std::mutex state_mu;

  // Runtime state
  std::atomic<bool> running{false};
  std::atomic<bool> connected{false};

  Impl(asio::io_context& io, std::string redis_host, uint16_t redis_port,
       const MessageRouter::PublisherFactory& publisher_factory,
       const MessageRouter::SubscriberFactory& subscriber_factory)
      : io(io), host(std::move(redis_host)), port(redis_port) {
    if (publisher_factory) {
      publisher = publisher_factory();
    } else if (!host.empty()) {
      publisher = std::make_unique<RedisClient>(host, port);
    }
    if (subscriber_factory) {
      subscriber = subscriber_factory();
    } else if (!host.empty()) {
      subscriber = std::make_unique<RedisSubscriber>(host, port);
    }
    if (!subscriber) {
      // No backend: nothing to wire up.
      return;
    }

    // Set the subscriber callbacks
    subscriber->SetMessageCallback([this, &io](const std::string& channel, const std::string& message) {
      SubscribeCallback cb;
      {
        std::lock_guard<std::mutex> lock(state_mu);
        auto it = subscriptions.find(channel);
        if (it != subscriptions.end()) {
          cb = it->second;
        }
      }
      if (cb) {
        // Post the callback onto the main io_context
        asio::post(io, [cb = std::move(cb), msg = message]() {
          cb(msg);
        });
      }
    });

    subscriber->SetErrorCallback([this](const std::string& error) {
      chirp::common::Logger::Instance().Warn("MessageRouter Redis error: " + error);
      connected = false;
    });

    subscriber->SetConnectCallback([this]() {
      chirp::common::Logger::Instance().Info("MessageRouter Redis connected");
      connected = true;

      // Re-subscribe to earlier channels: take a snapshot under the lock, then
      // send SUBSCRIBE outside it, so this and the caller's subscribe/unsubscribe
      // never wait on each other's lock.
      std::vector<std::string> channels;
      {
        std::lock_guard<std::mutex> lock(state_mu);
        channels.assign(subscribed_channels.begin(), subscribed_channels.end());
      }
      for (const auto& channel : channels) {
        subscriber->Subscribe(channel);
      }
    });
  }

  // Shared tail of the four typed Subscribe* entry points: record the
  // callback and channel under the lock, then send SUBSCRIBE outside it.
  bool SubscribeChannel(const std::string& channel, SubscribeCallback cb) {
    {
      std::lock_guard<std::mutex> lock(state_mu);
      subscriptions[channel] = std::move(cb);
      subscribed_channels.insert(channel);
    }

    if (subscriber) {
      return subscriber->Subscribe(channel);
    }
    return true;
  }

  void UnsubscribeChannel(const std::string& channel) {
    {
      std::lock_guard<std::mutex> lock(state_mu);
      subscriptions.erase(channel);
      subscribed_channels.erase(channel);
    }

    if (subscriber) {
      subscriber->Unsubscribe(channel);
    }
  }

  bool Start() {
    if (!subscriber) {
      // Local-only mode (no Redis backend): nothing to start.
      running = true;
      return true;
    }
    try {
      subscriber->Start();
      running = true;
      return true;
    } catch (const std::exception& e) {
      chirp::common::Logger::Instance().Error("Failed to start MessageRouter: " + std::string(e.what()));
      return false;
    }
  }

  void Stop() {
    running = false;
    if (subscriber) {
      subscriber->Stop();
    }
    // The subscriber thread is already joined inside Stop(), so there is no
    // concurrent access here; still take the lock to keep the discipline.
    std::lock_guard<std::mutex> lock(state_mu);
    subscribed_channels.clear();
    subscriptions.clear();
  }
};

MessageRouter::MessageRouter(asio::io_context& io,
                             std::string redis_host,
                             uint16_t redis_port,
                             PublisherFactory publisher_factory,
                             SubscriberFactory subscriber_factory)
    : io_(io), redis_host_(std::move(redis_host)), redis_port_(redis_port) {
  impl_ = std::make_unique<Impl>(io_, redis_host_, redis_port_,
                                 publisher_factory, subscriber_factory);
}

MessageRouter::~MessageRouter() {
  Stop();
}

bool MessageRouter::Start() {
  return impl_->Start();
}

void MessageRouter::Stop() {
  impl_->Stop();
}

bool MessageRouter::Publish(const std::string& channel, const std::string& message) {
  return PublishCount(channel, message) >= 0;
}

int64_t MessageRouter::PublishCount(const std::string& channel, const std::string& message) {
  if (!impl_->publisher) {
    return -1;
  }

  try {
    return impl_->publisher->PublishCount(channel, message);
  } catch (const std::exception& e) {
    chirp::common::Logger::Instance().Error("MessageRouter::Publish failed: " + std::string(e.what()));
    return -1;
  }
}

bool MessageRouter::SubscribeUserChat(const std::string& user_id, SubscribeCallback cb) {
  return impl_->SubscribeChannel(RouterChannels::UserChat(user_id), std::move(cb));
}

bool MessageRouter::SubscribeGroupChat(const std::string& group_id, SubscribeCallback cb) {
  return impl_->SubscribeChannel(RouterChannels::GroupChat(group_id), std::move(cb));
}

bool MessageRouter::SubscribeUserSocial(const std::string& user_id, SubscribeCallback cb) {
  return impl_->SubscribeChannel(RouterChannels::UserSocial(user_id), std::move(cb));
}

bool MessageRouter::SubscribeKickNotification(const std::string& instance_id, SubscribeCallback cb) {
  return impl_->SubscribeChannel(RouterChannels::KickNotification(instance_id), std::move(cb));
}

void MessageRouter::Unsubscribe(const std::string& channel) {
  impl_->UnsubscribeChannel(channel);
}

bool MessageRouter::SendChatMessage(const std::string& user_id,
                                    const std::string& message,
                                    std::function<bool(const std::string&)> local_send) {
  return SendChatMessageCount(user_id, message, std::move(local_send)) >= 0;
}

int64_t MessageRouter::SendChatMessageCount(const std::string& user_id,
                                            const std::string& message,
                                            std::function<bool(const std::string&)> local_send) {
  // 1. Try local delivery
  if (local_send && local_send(user_id)) {
    return 1;
  }

  // 2. Local delivery failed: forward via Redis Pub/Sub
  std::string channel = RouterChannels::UserChat(user_id);
  return PublishCount(channel, message);
}

bool MessageRouter::BroadcastToGroup(const std::string& group_id, const std::string& message) {
  std::string channel = RouterChannels::GroupChat(group_id);
  return Publish(channel, message);
}

} // namespace chirp::network
