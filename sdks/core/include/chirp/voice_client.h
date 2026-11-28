#pragma once

#include "sdk.h"
#include "proto/common.pb.h"
#include "proto/voice.pb.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace chirp {
namespace sdk {

class ChatClient;

// ---- Voice-plane callbacks (VOICE-RT SDK voice plane). ec only covers the
// transport layer (Timeout/Closed/Kicked) and protocol anomalies
// (BadResponse); business results (room does not exist, not the host, etc.)
// are read from resp/code. All callbacks fire on the SDK's internal io
// thread; the engine adapter layer dispatches back to the game thread.
using VoiceJoinCallback =
    std::function<void(const std::error_code& ec, const chirp::voice::JoinRoomResponse&)>;
using VoiceCreateRoomCallback =
    std::function<void(const std::error_code& ec, const chirp::voice::CreateRoomResponse&)>;
using VoiceRoomInfoCallback =
    std::function<void(const std::error_code& ec, const chirp::voice::GetRoomInfoResponse&)>;
// Operations such as mute/deafen/mic queue that only return a code.
using VoiceOpCallback = std::function<void(const std::error_code& ec, chirp::common::ErrorCode code)>;

// Server pushes (all notify frames with sequence==0, unpacked via OnNotify
// subscriptions).
using SpeakingCallback = std::function<void(const chirp::voice::SpeakingNotify&)>;
using ParticipantJoinedCallback =
    std::function<void(const chirp::voice::ParticipantJoinedNotify&)>;
using ParticipantLeftCallback = std::function<void(const chirp::voice::ParticipantLeftNotify&)>;
using ParticipantStateChangedCallback =
    std::function<void(const chirp::voice::ParticipantStateChangedNotify&)>;
using MicQueueStateCallback = std::function<void(const chirp::voice::MicQueueStateNotify&)>;

// Voice client: wraps ChatClient pointed at the voice service port. voice
// shares the [u32_be len][Packet] framing and LOGIN_REQ authentication with
// the chat gateway (chirp::auth::LoginRequest; in scaffold mode the token is
// the user_id), so connection/heartbeat/reconnect semantics are all reused
// from ChatClient; only voice-specific request wrappers and notify unpacking
// are added here (VOICE-RT).
class VoiceClient {
public:
  explicit VoiceClient(const ChatConfig& config);
  ~VoiceClient();

  VoiceClient(const VoiceClient&) = delete;
  VoiceClient& operator=(const VoiceClient&) = delete;
  VoiceClient(VoiceClient&&) = delete;
  VoiceClient& operator=(VoiceClient&&) = delete;

  // Connection and authentication (straight through to ChatClient; see sdk.h
  // for connection semantics/heartbeat/reconnect).
  void Connect();
  void Disconnect();
  ConnectionState GetState() const;
  void Login(const std::string& token, LoginCallback cb);

  // Rooms: create/join/leave/query. JoinRoom's response carries the server
  // tier (FULL_MIX/FORWARD_BYPASS and rtcp_feedback_ms, VOICE-RT bypass
  // tiers); the engine configures mixing or bypass accordingly.
  void CreateRoom(chirp::voice::RoomType type, const std::string& name,
                  int32_t max_participants, VoiceCreateRoomCallback cb);
  void JoinRoom(const std::string& room_id, const std::string& sdp_offer,
                VoiceJoinCallback cb);
  void LeaveRoom(const std::string& room_id, VoiceOpCallback cb);
  void FetchRoomInfo(const std::string& room_id, VoiceRoomInfoCallback cb);

  // Own state: mute microphone / mute speaker.
  void SetMute(const std::string& room_id, bool muted, VoiceOpCallback cb);
  void SetDeafen(const std::string& room_id, bool deafened, VoiceOpCallback cb);

  // Mic queue mode (VOICE-RT): host switches mode/approves/switches mics,
  // members apply/leave the mic.
  void SetMicMode(const std::string& room_id, chirp::voice::MicMode mode, VoiceOpCallback cb);
  void ApplyForMic(const std::string& room_id, VoiceOpCallback cb);
  // An empty target_user_id approves the head of the queue.
  void ApproveMic(const std::string& room_id, const std::string& target_user_id,
                  VoiceOpCallback cb);
  void ReleaseMic(const std::string& room_id, VoiceOpCallback cb);
  // The host hands the mic directly to target (bypassing the queue).
  void GrantMic(const std::string& room_id, const std::string& target_user_id,
                VoiceOpCallback cb);

  // Server push subscriptions (only one callback at a time; repeated Set
  // overwrites).
  void SetSpeakingCallback(SpeakingCallback cb);
  void SetParticipantJoinedCallback(ParticipantJoinedCallback cb);
  void SetParticipantLeftCallback(ParticipantLeftCallback cb);
  void SetParticipantStateChangedCallback(ParticipantStateChangedCallback cb);
  void SetMicQueueStateCallback(MicQueueStateCallback cb);

private:
  // Login identity (the server binds user_id to the session, so the user_id
  // in request bodies must match; empty when not logged in, in which case
  // requests are rejected as unauthenticated).
  std::string CurrentUserId() const;

  std::unique_ptr<ChatClient> client_;
  mutable std::mutex user_mu_;
  std::string user_id_;
  // Notify handles registered in the ctor and unsubscribed in the dtor.
  uint64_t speaking_handle_ = 0;
  uint64_t joined_handle_ = 0;
  uint64_t left_handle_ = 0;
  uint64_t state_handle_ = 0;
  uint64_t mic_queue_handle_ = 0;
  // Callback bodies (std::function assignment is callable from any thread).
  SpeakingCallback on_speaking_;
  ParticipantJoinedCallback on_joined_;
  ParticipantLeftCallback on_left_;
  ParticipantStateChangedCallback on_state_;
  MicQueueStateCallback on_mic_queue_;
};

} // namespace sdk
} // namespace chirp
