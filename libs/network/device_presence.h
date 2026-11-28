#pragma once

#include <memory>
#include <string>

#include "network/session.h"
#include "network/session_registry.h"
#include "proto/auth.pb.h"

namespace chirp::network {

/// @brief Multi-device online (P0) takeover reason: the copy sent down with
/// KICK_NOTIFY when a new login on the same platform takes over an older
/// session. Falls back to "device" with the legacy semantics when the raw
/// platform is empty (legacy clients have no platform concept, and the
/// normalized "default" must not surface in player-visible copy).
std::string LoginKickReason(const std::string& raw_platform);

/// @brief Fills resp->online_devices with the user's live (platform, device)
/// bindings minus `exclude` - the session that just logged in gets the
/// initial listing in its LoginResponse and must not list itself.
void FillOnlineDevices(const std::shared_ptr<SessionRegistry>& state,
                       const std::string& user_id,
                       chirp::auth::LoginResponse* resp,
                       const Session* exclude = nullptr);

/// @brief Notifies every other live session of user_id that one device's
/// online state changed (login -> online, disconnect/kick -> offline), as a
/// DEVICES_PRESENCE_NOTIFY (sequence 0, read-only, style-aligned with
/// KICK_NOTIFY). Registry-local by design: other instances of a multi-node
/// deployment do not hear about it, same as every other local notify.
void BroadcastDevicePresence(const std::shared_ptr<SessionRegistry>& state,
                             const std::string& user_id,
                             const std::string& platform,
                             const std::string& device_id,
                             bool online,
                             const Session* exclude = nullptr);

} // namespace chirp::network
