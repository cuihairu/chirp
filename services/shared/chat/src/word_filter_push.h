#pragma once

#include <memory>
#include <string>

#include "network/session.h"
#include "network/session_registry.h"
#include "proto/chat.pb.h"
#include "proto/gateway.pb.h"
#include "word_filter.h"

namespace chirp::chat {

/// @brief Shared wiring surface for the lexicon push protocol (one copy for
/// both basic and enhanced variants; semantic contract in the
/// "lexicon push protocol" section of docs/design-notes/word_filter.md).
/// The distributed variant has no lexicon wired in (no filtering), so it
/// does not take part in the push.

/// Fill the proto payload with the server's current lexicon state; omit the
/// text when known_version matches (conditional GET: the client skips
/// loading when the version is equal). With a null filter (not wired up),
/// leave the proto defaults intact: version 0 / enabled false / empty text.
void FillWordFilterLexicon(const WordFilter* filter, int64_t known_version,
                           WordFilterLexicon* lexicon);

/// FETCH dispatch (MsgID 2245 -> 2246): malformed body returns
/// INVALID_PARAM, unauthenticated returns AUTH_FAILED (following the guard
/// convention of the 2239-2244 range); everything else returns the current
/// lexicon.
void HandleWordFilterFetch(const gateway::Packet& pkt,
                           const std::shared_ptr<network::Session>& session,
                           const WordFilter* filter,
                           const std::string& authenticated_user_id);

/// Hot-reload broadcast (MsgID 2247): push the complete new lexicon to every
/// live session in the registry -- snapshot under the lock, deliver outside
/// it (mirroring the device-list broadcast); skip dead weak_ptrs. Lexicon
/// state is read fresh from filter. Called synchronously on the io thread
/// (via the set_on_reload callback path).
void BroadcastWordFilterUpdate(const std::shared_ptr<network::SessionRegistry>& state,
                               const WordFilter& filter);

}  // namespace chirp::chat
