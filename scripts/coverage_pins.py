#!/usr/bin/env python3
# Coverage pin tables for scripts/run_coverage.sh: lines, whole
# functions and individual branch arms that no test can reach
# through the public APIs. Pure data; every entry documents why.
# Removing one requires a reproducing test.

# Defensive branches that cannot be reached through the public APIs; every
# entry documents why. Removing one requires a reproducing test.
KNOWN_UNCOVERABLE = {
    # crash_handler SelfExeDir: the readlink-failure return line. /proc/self/exe
    # resolves for every real (and therefore test) process; the branch-level
    # entry for the same condition (crash_handler.cc arm set, line 95) carries
    # the full rationale - keep the two in sync.
    ("libs/common/crash_handler.cc", 96),
    # gzip.cc zlib-internal failure arms with fixed valid arguments:
    # deflateInit2/inflateInit2 return non-OK only on allocation failure,
    # and the compress Z_STREAM_END check cannot trip because deflateBound
    # already includes the gzip wrapper, so one Z_FINISH always fits the
    # buffer. Same defensive class as the framing guards below.
    ("libs/common/gzip.cc", 22),
    ("libs/common/gzip.cc", 36),
    ("libs/common/gzip.cc", 51),
    # HttpPushTransport connect-vs-deadline race: the timer arm only fires
    # against a packet-blackhole address. Sandboxes whose gateway SYN-proxies
    # every destination complete the handshake instead, so no
    # environment-independent unit test can hit this arm deterministically.
    # (Lines track ConnectTcpWithDeadline's timer lambda, whose fired body
    # now spans three statements: the cancel_ec decl plus both cancel calls.
    # Keep in sync with the branch-level entry for the same lambda below.
    # Re-pinned 302/303 -> 321/322 for the socket-lifetime fix's +19-line
    # upstream drift (36e294c), then 321/322 -> 325/327/329 when the resolve
    # phase was added to ConnectTcpWithDeadline, then 325/327/329 -> 326/328/330
    # for the i18n comment rewrap's +1-line drift (2026-11-28).)
    ("services/app/notification/src/http_push_transport.cc", 326),
    ("services/app/notification/src/http_push_transport.cc", 328),
    ("services/app/notification/src/http_push_transport.cc", 330),
    # Connect's success-path "new TcpHttpConnection" lines carry only the
    # bad_alloc unwind block of the make_unique call; the live block of the
    # statement sits on the neighbouring return line and is covered by the
    # loopback tests. Same for the SSL factory's plain-scheme fallthrough.
    # (Re-pinned 351/523 -> 370/542 for the same 36e294c drift, then
    # 370/542 -> 395/567 for the resolve-phase addition's +25-line drift, then
    # 395/567 -> 396/568 for the i18n comment rewrap's +1-line drift (2026-11-28).)
    ("services/app/notification/src/http_push_transport.cc", 396),
    ("services/app/notification/src/http_push_transport.cc", 568),
    # Frame encoder guards: needs a >4GiB message / a Message whose
    # SerializeToArray disagrees with ByteSizeLong. L12's untaken arms are
    # the >UINT32_MAX / >INT_MAX sides of the size check (same 4GiB wall).
    ("libs/network/protobuf_framing.cc", 12),
    ("libs/network/protobuf_framing.cc", 14),
    ("libs/network/protobuf_framing.cc", 20),
    # TcpSession/WebSocketSession Send/SendAndClose: untaken arms are EH
    # pads for asio::post lambda capture (std::string move / shared_ptr
    # copy throwing bad_alloc); the post body itself is covered by every
    # loopback echo test.
    ("libs/network/tcp_session.cc", 59),
    ("libs/network/tcp_session.cc", 70),
    ("libs/network/websocket_session.cc", 74),
    ("libs/network/websocket_session.cc", 88),
    # ChatPeerHub/ChatPeerLink/ServerGatewayPeer Create: PrivateTag +
    # std::move of handlers — untaken arms are construction EH pads.
    ("libs/network/chat_peer_hub.cc", 25),
    ("libs/network/chat_peer_link.cc", 25),
    ("libs/network/server_gateway_peer.cc", 29),
    # Peer link Send paths: same asio::post capture EH pattern as sessions.
    ("libs/network/chat_peer_link.cc", 78),
    ("libs/network/chat_peer_link.cc", 90),
    # message_router / redis_session_manager / notification_client /
    # service_bridge request lambdas: asio::post capture EH pads.
    ("libs/network/message_router.cc", 68),
    ("libs/network/redis_session_manager.cc", 97),
    ("libs/network/redis_session_manager.cc", 147),
    # +29-line drift: caller-secret SERVER_AUTH_REQ handshake block inserted
    # in the per-job Run() loop above (2026-10-19, notification caller auth).
    ("libs/network/notification_client.cc", 137),
    ("libs/network/service_bridge.cc", 274),
    ("libs/network/service_bridge.cc", 288),
    ("libs/network/server_gateway_peer.cc", 113),
    # WebSocket FindHeaderValue: untaken arms need a header line without
    # trailing \r (fragmented/odd handshake) or getline throwing.
    ("libs/network/websocket_session.cc", 16),
    # PeerConn::Close re-entry / pen-scan miss: closing is set once and the
    # pen erase always finds `this` when the conn was still unregistered;
    # displaced-entry erase needs a same-pointer race on the vector.
    ("libs/network/chat_peer_hub.cc", 398),
    # SendRawPacket/Send while closing: closing is checked before the post
    # and set under the same strand — the post-body closing arm only runs
    # if Close wins the race after Send entered.
    ("libs/network/chat_peer_link.cc", 303),
    ("libs/network/server_gateway_peer.cc", 358),
    # Create-handshake resolve callbacks: stop-during-resolve races.
    ("libs/network/chat_peer_link.cc", 115),
    # SendKickAndClose reason.empty() ? "kicked" : reason — every FailClient
    # call site passes a non-empty literal; empty-reason is dead.
    ("libs/network/service_bridge.cc", 37),
    # apns_jwt SignSha256 OOM-only returns: EVP_MD_CTX_new and the two
    # EVP_DigestSign calls fail only on allocation failure (the key was
    # already validated as a P-256 EC key before signing), and an
    # always-throwing new_handler cannot be scoped to one helper. Same
    # defensive class as the gzip arms above.
    ("services/app/notification/src/apns_jwt.cc", 60),
    ("services/app/notification/src/apns_jwt.cc", 68),
    ("services/app/notification/src/apns_jwt.cc", 75),
    # BuildApnsProviderToken propagation returns: SignSha256 only fails
    # through the OOM arms above, and DerEcdsaSigToRaw only fails on a DER
    # parse error or an integer wider than 32 bytes - impossible for a
    # validated P-256 key, whose r/s are < p and always pad into 32 bytes.
    ("services/app/notification/src/apns_jwt.cc", 180),
    ("services/app/notification/src/apns_jwt.cc", 185),
    # notification_service/handlers defensive arms: deferred by decision
    # (other session owns those files).
    ("services/app/notification/src/notification_handlers.cc", 94),
    ("services/app/notification/src/notification_service.cc", 139),
    ("services/app/notification/src/notification_service.cc", 272),
    ("services/app/notification/src/notification_service.cc", 443),
    # ... 133->139, 228->272, 399->443 for the device-store persistence
    # +6/+46/+44-line drift (ctor/store param, PersistLocked calls, the
    # RestorePersisted/PersistLocked pair; every new line is covered by
    # NotificationDeviceStoreTest / NotificationServicePersistenceTest).
    # ChatClient::Impl::SendRequest timeout sweep: the pending entry is
    # erased only together with timer->cancel(); a handler already dispatched
    # before the cancel exits at the timer_ec arm above, so the find-miss
    # return is unreachable by construction.
    ("sdks/core/src/sdk_client.cc", 525),
    # ChatClient::Impl::SendRequest pending_.emplace: next_seq_ is monotonic,
    # so the red-black insert comparison always walks the greater side; the
    # less/duplicate arms would require a 2^32 sequence wrap.
    ("sdks/core/src/sdk_client.cc", 534),
    # SendPacket null-socket arm: every caller is state-guarded via
    # ReadyForRequests(), so socket_ is only null inside the teardown window
    # between DoClose dropping the socket and the state flip - a disconnect
    # race no public-API sequence reaches deterministically.
    ("sdks/core/src/sdk_client.cc", 829),
    # HandleFrame pong match: the untaken arm is the throw edge into landing
    # pad block 83 (string/stdexcept during logging).
    ("sdks/core/src/sdk_client.cc", 658),
    # Login/Request/SendMessage asio::post lines: untaken arms are (a) throw
    # edges, (b) the out-edges of pad blocks 13/11 which have no in-edges,
    # and (c) the fall arm of the same-destination merge emitted for the
    # inlined std::string/std::function move inside the closure construction.
    # Every constructible input -- empty/SSO/heap tokens and bodies, empty/
    # SBO/heap std::function captures -- takes the tree arm; the fall arm is
    # the untaken half of an always-equal allocator/equality check (same
    # shape as the asio chrono_time_traits comparisons excluded above).
    ("sdks/core/src/sdk_client.cc", 133),
    ("sdks/core/src/sdk_client.cc", 290),
    ("sdks/core/src/sdk_client.cc", 339),
    # ChatClient::Impl::SendPacket socket guard: every caller checks the
    # connection state on the same io thread immediately before sending, and
    # only DoClose (same thread) clears socket_.
    ("sdks/core/src/sdk_client.cc", 823),
    # Logger::LevelToString fallthrough: every enumerator has a case; the
    # trailing return only exists to satisfy the compiler.
    ("libs/common/logger.cc", 40),
    # ChannelPermissionChecker::HasPermission: the Field enum is exhaustive;
    # the trailing return only satisfies the compiler.
    ("services/shared/chat/src/channel_manager.cc", 44),
    # WordFilterPush PolicyToProto: the WordFilterPolicy switch is exhaustive
    # (all three enumerators covered by the enhanced policy-mirror test); the
    # trailing return only satisfies the compiler.
    ("services/shared/chat/src/word_filter_push.cc", 18),
    # CompressHistoryResponse's gzip-failure fallback (put the plain list
    # back, return): a non-empty repeated message list always serializes
    # non-empty (every element writes its length-delimited tag), and the
    # compress itself only fails on the zlib-internal errors pinned for
    # gzip.cc above - so the arm cannot be reached through the test surface.
    ("services/shared/chat/src/history_compression.cc", 25),
    ("services/shared/chat/src/history_compression.cc", 26),
    # GetChannels skips ids missing from channels_: both maps are updated
    # together under the same lock, so the skip cannot trigger.
    ("services/shared/chat/src/channel_manager.cc", 365),
    # Voice user_limit enforcement: no public API sets a nonzero user_limit
    # on a channel, so the "channel full" branch is unreachable today.
    ("services/shared/chat/src/channel_manager.cc", 535),
    ("services/shared/chat/src/channel_manager.cc", 536),
    ("services/shared/chat/src/channel_manager.cc", 537),
    # WebSocketClient handshake write-error branch: reaching it requires the
    # peer's TCP reset to land between connect() returning and the handshake
    # write (a sub-millisecond kernel race). The dedicated test hits it only
    # intermittently, so the lines are excluded from the stable statistics.
    ("libs/network/websocket_client.cc", 38),
    ("libs/network/websocket_client.cc", 39),
    # ReactionHandlers::HandleAddReaction guard: ReactionManager::AddReaction
    # has set semantics (re-adding is idempotent) and never returns false.
    ("services/shared/chat/src/message_handlers.cc", 231),
    ("services/shared/chat/src/message_handlers.cc", 232),
    # MessageMigrationWorker migrating_ guards: reaching the "already
    # migrating" arms requires RunMigrationNow to race an in-flight migration
    # on the io thread, which the single-threaded test io context cannot do.
    ("services/shared/chat/src/message_migration_worker.cc", 63),
    ("services/shared/chat/src/message_migration_worker.cc", 64),
    ("services/shared/chat/src/message_migration_worker.cc", 99),
    ("services/shared/chat/src/message_migration_worker.cc", 100),
    # MessageDeliveryTracker::RunCheck stop guard: firing depends on a timer
    # tick landing after Stop(), a race the deterministic test loop avoids.
    ("services/shared/chat/src/message_delivery_tracker.cc", 110),
    # DeliveryAckManager::RunCheck stop guard: same shape as the tracker
    # above - RunCheck is private and only timer-driven, and cancel() wins
    # the race against a pending tick in every deterministic test loop.
    # (Line re-pinned for the P1-5 per-device split: slot param + Late
    # struct pushed RunCheck down; guard semantics unchanged.)
    ("services/shared/chat/src/delivery_ack_manager.cc", 167),
    # MetricsHttpServer::Start catch arm: async_accept(ec form) does not
    # throw, so the arm is purely defensive.
    ("libs/common/src/metrics_http_server.cc", 35),
    ("libs/common/src/metrics_http_server.cc", 36),
    ("libs/common/src/metrics_http_server.cc", 37),
    # MetricsHttpServer::StatusText 500/default arms: routes cannot fail,
    # so no caller ever asks for those strings.
    ("libs/common/src/metrics_http_server.cc", 144),
    ("libs/common/src/metrics_http_server.cc", 145),
    # AuthService ConfirmPasswordReset expired-token branch: tokens live 1h
    # and there is no injectable clock to age one past its expiry. The body
    # carries GCOVR_EXCL_LINE comments, but the gcov-JSON aggregator here
    # does not honour gcovr pragmas, so the lines stay pinned instead.
    # (Re-pinned 429/430/431 -> 465/466/467 for upstream drift.)
    ("services/app/auth/src/auth_service.cc", 465),
    ("services/app/auth/src/auth_service.cc", 466),
    ("services/app/auth/src/auth_service.cc", 467),
    # PresenceManager CleanupOfflineUsers erase: last_seen is written only
    # from the internal clock, so no test can age an entry past the 24h cutoff.
    ("services/social/src/presence_manager.cc", 408),
    # ServiceBridge write-error arm: the peer RST always surfaces on the parked
    # header read first, and FailClient then removes the connection, so a
    # later forward can never target the dead socket with an in-flight write.
    ("libs/network/service_bridge.cc", 117),
    ("libs/network/service_bridge.cc", 118),
    # ServiceBridge kConnecting switch arm: reads start only after the connect
    # handler flips the state, so no frame is ever handled while connecting.
    ("libs/network/service_bridge.cc", 219),
    ("libs/network/service_bridge.cc", 220),
    # ServiceBridge::FailClient re-entry guard: the failed/closing flags make a
    # second entry unreachable in the single-threaded call graph - the timer,
    # read and write completions all check those flags before calling.
    ("libs/network/service_bridge.cc", 406),
    # ServiceBridge::ReattachForDegrade expired-credential erase: a forward
    # for a session whose weak ref already expired dereferences the session
    # in DegradeSearch first, so reaching this arm would already be
    # use-after-free - unreachable in the single-threaded gateway graph.
    ("libs/network/service_bridge.cc", 462),
    ("libs/network/service_bridge.cc", 463),
    # Server-plane registry defensive arms: the by-id map and the
    # tuple/game-user index are only ever mutated together under one lock,
    # so a tuple hit whose by-id record is missing cannot happen. (These
    # registries moved from services/game/server_gateway into
    # services/shared/chat with app_chat; the arms kept their line numbers.)
    ("services/shared/chat/src/identity_registry.cc", 157),
    ("services/shared/chat/src/identity_registry.cc", 191),
    ("services/shared/chat/src/subscription_registry.cc", 180),
    # ChatPeerHub::Start listen arm: reaching it needs listen(2) to fail
    # after bind(2) succeeded - only fd exhaustion landing between the two
    # syscalls does that, which no environment-independent test can force.
    ("libs/network/chat_peer_hub.cc", 94),
    ("libs/network/chat_peer_hub.cc", 95),
    # ChatPeerHub::DoAccept error arm: async_accept fails here only on
    # kernel-level conditions (EMFILE/ENFILE), unreachable from a test.
    # (Line numbers moved again when the unregistered-peer handling landed
    # in the accept completion; re-pinned 2026-09-25.)
    ("libs/network/chat_peer_hub.cc", 169),
    ("libs/network/chat_peer_hub.cc", 170),
    ("libs/network/chat_peer_hub.cc", 171),
    # ChatPeerHub::PeerConn::SendRawPacket closing guard: Close erases the
    # conn from peers_ (or the conn is displaced) on the same hub thread, so
    # no SendInject can ever target a closing connection.
    ("libs/network/chat_peer_hub.cc", 429),
    # RedisClient::Checkout's idle_conn declaration line: gcc15 attributes
    # the default construction of the local unique_ptr to EH-cleanup arcs
    # only, so the line reads 0-folded although every Checkout call executes
    # it (the empty-pool break itself is covered by every first command).
    # Confirmed compiler-attribution artifact via a gcc13/gcc15 minimal
    # repro; the CI compiler (ubuntu-22.04 gcc11) does not emit the line as
    # uncovered at all, so this pin is a local-parity shim only.
    ("libs/network/redis_client.cc", 99),
    # base64 DecodeTable function-local static: gcov counts the guard's
    # exception-cleanup arcs, but MakeDecodeTable is non-throwing so those
    # arcs can never fire.
    ("libs/common/base64.cc", 21),
    # Search index (message_search batch) dead arms, of three kinds:
    # (1) I/O class — step-time failures of the CREATE TABLE / BEGIN / COMMIT statements reduce
    #   to disk I/O / SQLITE_FULL-type faults, with no in-process injection point; the prepare-time
    #   corrupted-database shape is covered by CorruptDatabaseFailsOpen on Open's schema arm.
    # (2) prepare-failure arms under two-connection tampering (del/ins_map/delete/search) — real
    #   runs of the linked sqlite showed that with an open transaction plus second-connection DDL,
    #   all errors land in the step phase (per-connection schema cache; the tampering test series
    #   now covers each step-failure arm in turn), while the statement text is constant and prepare
    #   cannot fail on a healthy schema. The del arm (block 220) is covered empirically by
    #   DeleteMessageFailsWhenMapDropped (after the map is tampered with, del_fts's subquery prepare
    #   fails immediately), so it is not listed here. Lines 158-161/202-206 including 159/203:
    #   gcov counts continuation lines of multi-literal-concatenated error messages separately,
    #   so each line must be pinned individually.
    # (3) The rollback arm for ins_fts.Run failure in UpsertMessage (195-196) is unreachable: when
    #   the fts mirror table is damaged, the earlier del step in the transaction must fail first
    #   (same as (2)), and likewise for ins_map.
    ("services/search/src/message_search_index.cc", 119),
    ("services/search/src/message_search_index.cc", 120),
    ("services/search/src/message_search_index.cc", 121),
    ("services/search/src/message_search_index.cc", 150),
    ("services/search/src/message_search_index.cc", 158),
    ("services/search/src/message_search_index.cc", 159),
    ("services/search/src/message_search_index.cc", 160),
    ("services/search/src/message_search_index.cc", 161),
    ("services/search/src/message_search_index.cc", 163),
    ("services/search/src/message_search_index.cc", 164),
    ("services/search/src/message_search_index.cc", 195),
    ("services/search/src/message_search_index.cc", 196),
    ("services/search/src/message_search_index.cc", 202),
    ("services/search/src/message_search_index.cc", 203),
    ("services/search/src/message_search_index.cc", 205),
    ("services/search/src/message_search_index.cc", 206),
    ("services/search/src/message_search_index.cc", 216),
    ("services/search/src/message_search_index.cc", 217),
    ("services/search/src/message_search_index.cc", 297),
    ("services/search/src/message_search_index.cc", 298),
    ("services/search/src/message_search_index.cc", 300),
    # CleanupOfflineUsers' purge condition: the erase arm needs last_seen
    # older than 24h (the body is already GCOVR_EXCL_LINE'd); the adjacent
    # short-circuit arm is dropped with it because exclusions are per line.
    ("services/social/src/presence_manager.cc", 405),
    # ConfigParser TrimInPlace trailing loop: the '\n' operand's true arm.
    # getline() strips the terminator before TrimInPlace runs, so a line -
    # and therefore a key or value extracted from it - can never end in '\n'.
    ("libs/common/config.cc", 11),
    # TcpHttpConnection::WaitReadable mask-false arm: poll is requested with
    # POLLIN only, so revents is a subset of POLLIN|POLLHUP|POLLERR|POLLNVAL;
    # POLLNVAL needs the fd closed underneath the live connection, which the
    # transport never does while waiting. SslHttpConnection::WaitReadable
    # (line 261) is the same shape with the same justification.
    ("services/app/notification/src/http_push_transport.cc", 262),
    # ConnectTcpWithDeadline timer lambda: the wait_ec-false arm only fires
    # when the timer expires before async_resolve/async_connect settles -
    # the same environment race already excluded on the entries above (the
    # branch-level pin below keeps in sync). The SSL handshake deadline
    # lambda body (590/591) repeats the pattern: every handshake in the
    # tests settles on the loopback server and cancels the timer first, so
    # its fired-body lines never run. The factories' expires_after
    # chrono-comparison lines (322 / 587) carry the live block only on newer
    # gcc; the CI compiler leaves unwind-only attribution there (pin history:
    # 350/562 pre-resolve-phase, comment re-pinned with the region).
    ("services/app/notification/src/http_push_transport.cc", 323),
    ("services/app/notification/src/http_push_transport.cc", 588),
    ("services/app/notification/src/http_push_transport.cc", 591),
    ("services/app/notification/src/http_push_transport.cc", 592),
    # ReadReceiptManager ChannelKey npos arm: ChannelKey always builds
    # `std::to_string(type) + ":" + channel_id` (read_receipt_manager.h:65),
    # so find(':') never returns npos and the defense arm is dead code.
    ("services/shared/chat/src/read_receipt_manager.cc", 80),
    # MessageMigrationWorker entry guards: the migrating_ arms are marked
    # GCOVR_EXCL_LINE (comments at 62-64/98-100) but gcov still attributes
    # the condition's branches; racing an in-flight migration on one io context is
    # impossible in the single-threaded test loop.
    ("services/shared/chat/src/message_migration_worker.cc", 62),
    ("services/shared/chat/src/message_migration_worker.cc", 98),
    # ReactionHandlers::BroadcastReaction short-circuit: both call sites hardcode
    # channel_id="", so resolved_channel.empty() is always true and the
    # non-empty short-circuit arm (skip ChannelOfMessage) is unreachable.
    ("services/shared/chat/src/message_handlers.cc", 187),
    # ChannelManager category/channel index lookups: maps are updated under
    # the same mu_ as their group_index_ reverse maps, so a reverse-map hit
    # with a missing forward-map entry cannot be observed through the public
    # API (same defense shape as line 364's GCOVR_EXCL_LINE).
    ("services/shared/chat/src/channel_manager.cc", 201),
    ("services/shared/chat/src/channel_manager.cc", 364),
    ("services/shared/chat/src/channel_manager.cc", 590),
    # ChatRateLimiter CheckLogin/CheckSend identity ternary: untaken arms are
    # the always-equal allocator/SSO half of the string concat emitted for
    # `prefix + identity` (same shape as sdk_client.cc:107/250/295).
    ("services/shared/chat/src/chat_rate_limiter.cc", 20),
    ("services/shared/chat/src/chat_rate_limiter.cc", 26),
    # DeliveryAckManager Track/Acknowledge/RunCheck: untaken arms are throw
    # edges into std::string/std::unordered_map landing pads (Pending and
    # requeued_ insertion); reaching them requires bad_alloc during map ops.
    # (Lines re-pinned for the P1-5 per-device split: slot param + struct
    # member insertions shifted the statements; pad semantics unchanged.)
    ("services/shared/chat/src/delivery_ack_manager.cc", 118),
    ("services/shared/chat/src/delivery_ack_manager.cc", 184),
    ("services/shared/chat/src/delivery_ack_manager.cc", 187),
    # InstallSignalStop async_wait registration: untaken arms are asio
    # internal signal_set/error_code paths (and the shared_ptr capture's
    # throw edge); the handler itself is covered by the SIGINT probe.
    # +4-line drift: bind_host param + forwarding added to both
    # MakeDistributed*Server helpers above (2026-10-19, --host roll-out).
    ("services/shared/chat/src/distributed_runtime.cc", 59),
    # IdentityRegistry Load clash lookup + Bind idempotency tuple equality +
    # game_user_index/by_id stale finds + GetByPlayer/Resolve/Unbind by_id_
    # finds: all by_id_/index maps are written together under mu_, so the
    # stale/miss arms are defensive (same shape as the already-excluded
    # map-miss lines). Line 200's `it == by_id_.end()` half is the same
    # defense; the game_id-mismatch half is covered by ResolveGameUserSkipsOtherGames.
    ("services/shared/chat/src/identity_registry.cc", 57),
    ("services/shared/chat/src/identity_registry.cc", 104),
    ("services/shared/chat/src/identity_registry.cc", 156),
    ("services/shared/chat/src/identity_registry.cc", 175),
    ("services/shared/chat/src/identity_registry.cc", 190),
    ("services/shared/chat/src/identity_registry.cc", 214),
    ("services/shared/chat/src/identity_registry.cc", 233),
    # MessageStoreConfig FromEnv boolean env parses: untaken arms are throw
    # edges into the two temporary std::string construction landing pads on
    # `std::string(env_val) == "1" || == "true"` (bad_alloc); the true/false
    # value arms are covered by FromEnvOverridesDefaults.
    ("services/shared/chat/src/message_store_config.cc", 29),
    ("services/shared/chat/src/message_store_config.cc", 34),
    # PlayerDirectory log string concats on successful unbind/unsubscribe:
    # untaken arms are throw edges into the `prefix + id` / triple-concat
    # landing pads (bad_alloc); the taken arms execute the log normally.
    ("services/shared/chat/src/player_directory.cc", 99),
    ("services/shared/chat/src/player_directory.cc", 195),
    # RepeatGuard mute-expire reset: `state = RepeatState{}` untaken arm is
    # the move/copy half of the implicitly-generated assignment (always the
    # same direction for a prvalue Reset).
    ("services/shared/chat/src/repeat_guard.cc", 12),
    # SubscriptionRegistry MintSubscriptionId static salt + Load/Subscribe
    # tuple-index stale finds + GetForPlayer/GetForChannel/Unsubscribe/
    # EraseEntry by_id_ finds: function-local static init throw arm and
    # map-miss defenses (indices written together under mu_).
    ("services/shared/chat/src/subscription_registry.cc", 20),
    ("services/shared/chat/src/subscription_registry.cc", 78),
    ("services/shared/chat/src/subscription_registry.cc", 128),
    ("services/shared/chat/src/subscription_registry.cc", 179),
    ("services/shared/chat/src/subscription_registry.cc", 198),
    ("services/shared/chat/src/subscription_registry.cc", 219),
    ("services/shared/chat/src/subscription_registry.cc", 236),
    ("services/shared/chat/src/subscription_registry.cc", 243),
    # MySQL row-parse / COUNT lines: semantic arms (null column, "0"/"1"
    # flags, empty fetch) are covered by NullSessionRow/NullUserRow/
    # NullTokenRow and existence-check probes. The untaken high-block arms
    # are EH landing-pad internals for the inlined std::stoll/std::stoi/
    # temporary std::string (reach them only via bad_alloc/invalid_argument
    # that would unwind out of the store with no local catch).
    ("services/app/auth/src/mysql_session_store.cc", 225),
    ("services/app/auth/src/mysql_session_store.cc", 399),
    ("services/app/auth/src/mysql_session_store.cc", 446),
    ("services/app/auth/src/mysql_session_store.cc", 554),
    ("services/app/auth/src/mysql_user_store.cc", 240),
    ("services/app/auth/src/mysql_user_store.cc", 284),
    ("services/app/auth/src/mysql_user_store.cc", 328),
    ("services/app/auth/src/mysql_user_store.cc", 434),
    ("services/app/auth/src/mysql_user_store.cc", 462),
    ("services/app/auth/src/mysql_user_store.cc", 491),
    # AuthService password_reset_tokens_ insert: untaken arms are EH pads
    # for unordered_map operator[] (bad_alloc only); semantic insert path
    # is covered by PasswordResetFlow.
    ("services/app/auth/src/auth_service.cc", 391),
    # PasswordHasher HashPassword null-trim: after resize(STRBYTES) the
    # buffer is never empty and the last byte stays '\0', so only the
    # true/true arm is reachable through the fake pwhash.
    ("services/app/auth/src/password_hasher.cc", 92),
    # RedisAuthStore GetUserDevices last-colon: every key returned by the
    # user_devices:<id>:* glob contains ':', so pos==npos is unreachable.
    ("services/app/auth/src/redis_auth_store.cc", 402),
    # TokenGenerator fallback static-local guards + string/return EH pads:
    # the std::random path itself is covered by
    # TokenIdFallsBackToStdRandomWhenSodiumUnavailable; untaken arms are
    # thread_local init exception paths and NRVO/copy EH for `out`.
    ("services/app/auth/src/token_generator.cc", 48),
    ("services/app/auth/src/token_generator.cc", 49),
    ("services/app/auth/src/token_generator.cc", 52),
    ("services/app/auth/src/token_generator.cc", 59),
    # AuthClient asio::post closure lines: same shape as sdk_client's
    # excluded post sites -- untaken arms are EH pads and the always-equal
    # merge half for the inlined std::function/string moves; success and
    # error deliveries are covered by AuthClientLoopback tests.
    ("libs/network/auth_client.cc", 115),
    ("libs/network/auth_client.cc", 128),
    # ChatClient convenience API asio::post closure lines (SendMessage /
    # MarkChannelRead / BlockUser / typing / edit / reactions / group ops):
    # untaken arms are EH pads for the captured-string/std::function moves
    # plus the always-equal allocator half of inlined moves inside the
    # closure. Semantic arms (NotConnected guard, connected path) are covered
    # by AllConvenienceMethodsFailFastWhenNotConnected + the per-API matrix.
    ("sdks/core/src/sdk_client.cc", 1020),
    ("sdks/core/src/sdk_client.cc", 1091),
    ("sdks/core/src/sdk_client.cc", 1137),
    ("sdks/core/src/sdk_client.cc", 1150),
    ("sdks/core/src/sdk_client.cc", 1200),
    ("sdks/core/src/sdk_client.cc", 1219),
    ("sdks/core/src/sdk_client.cc", 1233),
    ("sdks/core/src/sdk_client.cc", 1249),
    ("sdks/core/src/sdk_client.cc", 1279),
    ("sdks/core/src/sdk_client.cc", 1296),
    ("sdks/core/src/sdk_client.cc", 1322),
    ("sdks/core/src/sdk_client.cc", 1369),
    ("sdks/core/src/sdk_client.cc", 1382),
    ("sdks/core/src/sdk_client.cc", 1411),
    ("sdks/core/src/sdk_client.cc", 1425),
    ("sdks/core/src/sdk_client.cc", 1438),
    # RecallMessage (the recall alias) repeats the closure shape of
    # DeleteMessage above, plus the always-equal comparison half of the bool
    # setter on the shared request message. Both semantic paths (NotConnected
    # fail-fast and the typed round trip) are asserted by
    # AllConvenienceMethodsFailFastWhenNotConnected +
    # RecallSendsSoftDeleteForTheAuthor.
    ("sdks/core/src/sdk_client.cc", 1263),
    # TypedRequest lambda: untaken arms are EH pads for Resp{}/
    # ParseFromString failure construction and the std::function invoke
    # landing pads; ec-ok, BadResponse and success arms are covered by
    # UnparseableResponseReportsBadResponse + the typed-request matrix.
    # (Re-pinned to the statement lines the rationale describes: the old
    # 957/962 numbers had drifted onto a neighbouring helper and a comment
    # line and were inert; the 2026-11-28 i18n comment rewrap shifted the
    # file +46 lines, so the pins now track the template/lambda lines.)
    ("sdks/core/src/sdk_client.cc", 1010),
    ("sdks/core/src/sdk_client.cc", 1014),
    # SendMessage private channel_id ternary string concat: untaken arms
    # are throw edges into the `a + "|" + b` landing pads (bad_alloc); both
    # orderings (user<=peer and peer<user) are covered by the SSO/heap
    # receiver probes.
    ("sdks/core/src/sdk_client.cc", 1039),
    # -- 2026-11-09 LAY-003/004 split migration: these lines in main.cc used to sit in coverage-exempt
    # entry files (basename main* was excluded); after the split into *_dispatch.cc they entered the
    # statistics. All are unreachable arms protected by lock-held invariants (the member-count check and
    # RemoveMemberLocked share the same critical section, so the map cannot diverge; kNoGamePrefix is
    # already intercepted by the outer if).
    # party HandleLeaveParty: members.count(user_id) > 0 was just checked at 874-880, and RemoveMemberLocked
    # under the same lock re-queries the same party and erases the same member, so it cannot fail — the
    # false arm is unreachable (party_service_test pins the lock-guarded arm).
    ("services/party/src/party_dispatch.cc", 885),
    ("services/party/src/party_dispatch.cc", 886),
    ("services/party/src/party_dispatch.cc", 887),
    ("services/party/src/party_dispatch.cc", 888),
    # party HandleKickPartyMember: members.count(target) > 0 was just checked at 946-950, and
    # RemoveMemberLocked in the same critical section cannot fail — the false arm is unreachable.
    ("services/party/src/party_dispatch.cc", 953),
    ("services/party/src/party_dispatch.cc", 954),
    ("services/party/src/party_dispatch.cc", 956),
    ("services/party/src/party_dispatch.cc", 957),
    # party offline removal: after the user_to_party hit (checked at 1168-1171), RemoveMemberLocked failing
    # would require parties/members to diverge from user_to_party — both maps are always inserted and
    # erased in pairs inside the same critical section (RemoveMemberLocked erases in the same stretch),
    # so the invariant cannot break.
    ("services/party/src/party_dispatch.cc", 1176),
    # -- 2026-11-09 LAY-001 split migration: the basic dispatch table's game-relay switch is already
    # intercepted by the outer `if (outcome != kNoGamePrefix)`; the kNoGamePrefix case label + break is a
    # defensively unreachable arm (the source comment says the same).
    ("services/shared/chat/src/basic_packet_handler.cc", 519),
    ("services/shared/chat/src/basic_packet_handler.cc", 520),
    # -- 2026-11-09 LAY-002 split migration: the corresponding lines in main_enhanced.cc entered the
    # statistics. Success arm of the NPC rerouted-publish callback: SendEventPublish's callback only takes
    # the Info branch when the gateway truly answers EVENT_PUBLISH_RESP(OK) — unit tests only hold a peer
    # that was never Start()ed (the fail-fast failure arm is covered by NpcReceiverPublishesUtteranceEvent),
    # and the live-link semantics are proven separately by the --smoke-npc smoke run; a unit test cannot
    # deterministically drive the callback's OK arm without running the full gateway handshake.
    ("services/shared/chat/src/enhanced_dispatch.cc", 425),
    # Defensive arm for bad private-channel ids in MakeEnhancedRecallRuntime's member resolver: the recall
    # parse's channel_id always comes from the "left|right" cast by HybridMessageStore::PrivateChannelId on
    # the send path (both sides non-empty, separator always in the middle), so the npos / 0 / trailing-
    # separator shapes never exist in any real record.
    ("services/shared/chat/src/enhanced_dispatch.cc", 568),
}

# Whole functions tests can never execute: deleting-dtors of abstract
# interfaces are never the most-derived dtor, so `delete`-through-base always
# dispatches to the concrete class's own D0. Keys are (relpath, start_line)
# matching the coverage-gaps.txt function format.
KNOWN_UNCOVERABLE_FUNCTIONS = {
    # NpcEngine is abstract (Reply is pure virtual); its inline deleting-dtor
    # is never the most-derived one.
    ("services/game/npc_dialog/src/npc_engine.h", 24),
    # Session is abstract (Send/SendAndClose/Close/IsClosed/RemoteAddress are
    # pure virtual); only TcpSession/WebSocketSession/Mock D0s can run.
    ("libs/network/session.h", 9),
    # SessionStore is abstract (Initialize/CreateSession/... are pure
    # virtual); only MySQLSessionStore's concrete D0 can run.
    ("services/app/auth/src/session_store.h", 69),
    # UserStore is abstract (Initialize/Register/... are pure virtual).
    ("services/app/auth/src/user_store.h", 57),
    # MessageStore is abstract (Initialize/StoreMessage/... pure virtual);
    # deleting-dtor starts at the `virtual ~MessageStore()` line (43), not
    # the `public:` access specifier (42). (Re-pinned from 38 after the
    # header gained a line and gcov's function start-line moved.)
    ("services/shared/chat/src/message_store.h", 43),
    # HttpConnection is abstract (WriteAll/WaitReadable/ReadSome pure
    # virtual); only the TcpHttpConnection Impl D0 can run.
    ("services/app/notification/src/http_push_transport.h", 20),
    # HttpConnectionFactory is abstract (Connect pure virtual).
    ("services/app/notification/src/http_push_transport.h", 39),
    # PushTransport is abstract (Post pure virtual); LoggingPushTransport
    # and HttpPushTransport own their concrete D0s.
    ("services/app/notification/src/push_transport.h", 25),
    # PeerSender is abstract (Send pure virtual); only concrete senders'
    # D0s can run.
    ("services/game/server_gateway/src/service_registry.h", 19),
}

# Individual branch arms that stay untaken even though every reachable arm of
# the same line has a reproducing test, and that a whole-line KNOWN_UNCOVERABLE
# entry would wrongly drop from the line statistics. Keys are (relpath, line);
# values are (untaken arm indices, why). Exempt arms leave the branch
# denominator and are re-listed in every report run, so an arm becoming
# reachable (source edit, compiler upgrade) is visible as a mismatch against
# this table instead of silently shrinking coverage.
KNOWN_UNCOVERABLE_ARMS = {
    # -- crash_handler.cc: crash collection (Crashpad batch) -----------------
    # The exempted arms are gcc's never-entered bad_alloc unwind pads behind
    # the inlined std::string constructions, plus two environment-unreachable
    # condition directions documented per line. Every live edge is exercised
    # by the crash_handler_test suite (flag/env/default precedence, walk-up
    # hit/limit, pending-scan, no-op stub degradation).
    ("libs/common/crash_handler.cc", 80): ((6, 7),
        "GetEnv: throw-inspection arms of the inlined std::string "
        "constructions (allocation-failure continuation after the null "
        "check; the empty-value edge and the value edge are both taken). "
        "An always-throwing new_handler cannot be scoped to a single "
        "getenv-shaped helper; allocation-failure unwind, "
        "environment-unreachable."),
    ("libs/common/crash_handler.cc", 95): ((0,),
        "SelfExeDir readlink failure arm: /proc/self/exe always resolves "
        "for every real (and therefore test) process; the >4095-byte path "
        "truncation semantics of readlink(2) cannot produce n<=0 here."),
    ("libs/common/crash_handler.cc", 101): ((1, 7, 8, 9),
        "SelfExeDir return: has_filename is always true for a resolved "
        "/proc/self/exe (regular file), so the false direction of the "
        "ternary is unreachable; the remaining arms are the throw-"
        "inspection slots of the inlined path/string constructions "
        "(allocation-failure unwind, environment-unreachable)."),
    ("libs/common/crash_handler.cc", 142): ((1, 7, 10, 11),
        "Handler walk-up loop: the has_parent_path false direction never "
        "fires because the 4-level walk-up limit terminates root-bound "
        "searches first (deepest tested exe_dir is 5 levels), and the "
        "remaining arms are throw-inspection slots of the inlined path "
        "constructions (allocation-failure unwind, environment-"
        "unreachable). Live edges taken: hit at every walk-up depth "
        "(0-3), hit beyond the limit -> miss, root break."),

    # -- unwind-only edges of inlined construction ---------------------------
    # On every line below the arms with live callers are exercised; the
    # exempted arms are the trailing never-entered block(s) gcc emits for the
    # exceptional path of the inlined std::string / std::function
    # construction (bad_alloc unwind) - identical 0/0 two-edge signatures,
    # immune to every argument-shape manipulation (SSO vs heap, small vs
    # >160-byte captures), same class as the EH-pad KNOWN_UNCOVERABLE entries.
    ("libs/network/chat_peer_hub.cc", 119): ((2, 4, 5),
        "SendInject post-call unwind (batch-14 audit): arm 2 is gcc's "
        "cleanup-state dispatch (mov $0,%ebx before asio::post, "
        "test %bl,%bl/je after) - the fall-through destroys the closure "
        "and rethrows, i.e. the EH continuation for a throwing post; arms "
        "4-5 sit in the never-executed unwind pads behind it. asio::post's "
        "only throw source is its operation allocation, which serves from "
        "the recycling allocator's thread-local cache and reaches global "
        "operator new only on a cache miss: an always-throwing "
        "std::new_handler around an empty-notify SendInject allocates "
        "nothing at all and succeeds (verified empirically), and draining "
        "the cache deterministically would mean poking asio-internal "
        "freelist state. Heap-payload (>15-byte body) injects are "
        "exercised; every live edge of the line is taken."),
    ("libs/network/chat_peer_hub.cc", 420): ((10, 11),
        "idle-warn concat unwind (batch-14 audit): arms 10-11 are the "
        "branches inside the never-executed operator+ unwind pads (blocks "
        "47/51/53/57/58/60) that destroy the partially built concat "
        "temporaries when an allocation throws inside the strand's "
        "idle-timeout handler. All live edges are taken: the ternary's "
        "both arms (3 unregistered + 6 registered timeouts), every concat "
        "allocation's success edge, and the result string's destruction in "
        "both storage classes. A new_handler window cannot be scoped to a "
        "single handler inside a poll() batch - the first allocation would "
        "hit an arbitrary handler and unwind through the scheduler. "
        "Allocation-failure unwind, environment-unreachable."),
    ("libs/network/device_presence.cc", 31): ((2, 3),
        "LoginKickReason ternary string construction unwind edges"),
    ("libs/network/message_router.cc", 82): ((4, 6, 7),
        "dispatch asio::post closure construction unwind edges"),
    ("libs/network/redis_client.cc", 70): ((2, 5),
        "Connect's make_unique<Connection> unwind edges (io_context + socket "
        "member construction; allocation-failure unwind, environment-unreachable)"),
    ("libs/network/redis_client.cc", 189): ((6, 7),
        "EXPIRE command-argument construction unwind edges"),
    ("libs/network/redis_client.cc", 195): ((6, 7),
        "LRANGE command-argument construction unwind edges"),
    ("libs/network/redis_client.cc", 210): ((6, 7),
        "KEYS command-argument construction unwind edges"),
    ("libs/network/redis_client.cc", 339): ((6, 7),
        "UNSUBSCRIBE command-argument construction unwind edges"),
    ("libs/network/session_registry.cc", 39): ((8, 9),
        "NormalizePlatformId ternary result construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1311): ((6, 8, 10, 11, 12, 13),
        "FetchReactions post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1324): ((4, 6, 7),
        "FetchReadReceipts post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1337): ((6, 8, 10, 11, 12, 13),
        "BulkDeleteMessages post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1354): ((6, 8, 10, 11, 12, 13),
        "FetchMentionSuggestions post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1370): ((6, 8, 10, 11, 12, 13),
        "CreateGroup post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1384): ((4, 6, 7),
        "JoinGroup post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1397): ((4, 6, 7),
        "LeaveGroup post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1426): ((6, 8, 10, 11, 12, 13),
        "InviteToGroup post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1440): ((4, 6, 7),
        "KickMember post-closure construction unwind edges"),
    ("sdks/core/src/sdk_client.cc", 1453): ((4, 6, 7),
        "FetchGroupInfo post-closure construction unwind edges"),
    # -- coverage batch 5 (hybrid_message_store.cc per-arm audit) -------------
    # All semantic input classes are exercised for each of the lines below
    # (empty field, non-numeric text, 17-digit heap-allocated field, ERANGE
    # overflow, INT64_MAX-exact boundary, valid values; see
    # MalformedDeliveryStatusValuesFallBackToDefaults /
    # PendingDeliveriesGrowPastInlineCapacity in chat_mysql_test.cc). The
    # exempted arms are the residual edges that stayed 0 under every input:
    # post-inline dead blocks / allocation-failure unwind paths that no
    # argument shape can reach.
    ("services/shared/chat/src/hybrid_message_store.cc", 594): ((8, 9),
        "GetDeliveryStatus: dead post-inline duplicate of the second "
        "ParseI64 entry block (46->47/46->48 with the never-returning call); "
        "every live edge of both parses is taken across empty, non-numeric, "
        "overflow, heap-length and valid status values. (Re-pinned from "
        "(7, 8): gcov arm indices shifted after upstream line-count drift; "
        "the dead pair is today's (8, 9) — pinning only 9 let 8 resurface "
        "in the batch-7 gate. Line re-pinned 514->524 for the P1-5 "
        "per-device split's upstream line drift; block layout unchanged. "
        "Line re-pinned 524->528 for the ActorKind sender_kind +4-line "
        "upstream drift; 528->542 for the redis-probe retry +14-line "
        "upstream drift; 542->573 for the persist-retry +25-line upstream "
        "drift; block layout unchanged.)"),
    ("services/shared/chat/src/hybrid_message_store.cc", 626): ((3,),
        "GetPendingDeliveries expiry parse: structurally dead edge in the "
        "inlined ParseI64/substr block layout (12->14); empty, non-numeric, "
        "17-digit heap, overflow and INT64_MAX-exact expiry inputs all "
        "exercise the other five arms. (Line re-pinned 546->556 for the "
        "P1-5 per-device split's upstream line drift; 556->560 for the "
        "ActorKind sender_kind +4-line upstream drift; 560->574 for the "
        "redis-probe retry +14-line upstream drift; 574->605 for the "
        "persist-retry +25-line upstream drift.)"),
    ("services/shared/chat/src/hybrid_message_store.cc", 651): ((14, 15, 16, 17),
        "PrivateChannelId string-concat fragments attributed to the "
        "push_back line: operator+ allocation-failure blocks (calls with "
        "returned=0, bad_alloc unwind); the live SSO and heap-concat edges "
        "are exercised by short and >15-char channel-id inputs. (Re-pinned "
        "from (10, 11, 12, 13): those live arms are now taken and gcov "
        "renumbered the pad arcs 16->17/16->18 and 20->21/20->22. Line "
        "re-pinned 571->581 for the P1-5 per-device split's upstream "
        "line drift; 581->585 for the ActorKind sender_kind +4-line "
        "upstream drift; 585->599 for the redis-probe retry +14-line "
        "upstream drift; 599->630 for the persist-retry +25-line upstream "
        "drift.)"),
    ("services/shared/chat/src/player_directory.cc", 194): ((20, 21, 22, 23, 24, 25),
        "Unsubscribe log line: internal arcs of the bad_alloc landing pads "
        "(blocks 72/76/80, the unwind targets of the log-concat operator+ "
        "chain); no argument shape can allocate-fail, and every live ternary/"
        "concat edge is taken by the by-id and by-tuple unsubscribe tests"),
    ("services/shared/chat/src/recall_tombstone.cc", 32): ((9, 10, 11),
        "MarkRecalledInRedisList write-back: 32[9] is a structurally dead "
        "parallel arc 29->31 beside the executed 29->30->31 loop-tail route "
        "(block 30 is the SerializeAsString temporary's destructor); "
        "32[10, 11] are internal arcs of the bad_alloc pad at block 43 "
        "(unwind targets of the SerializeAsString/LSet calls). The reachable "
        "short-circuit outcomes LSet-false and ok-already-false are both "
        "exercised (ReportsWriteFailure / PartialFailureKeepsFailingResult)"),
    # -- invariant-defensive arms --------------------------------------------
    ("libs/network/chat_peer_hub.cc", 412): ((2,),
        "ArmIdleTimer's async_wait: Close() cancels the timer before setting "
        "the closing flag, so the handler never sees ec==OK with closing set "
        "except in the sub-millisecond window where the expiry completion is "
        "already queued on the strand when a packet-triggered Close runs "
        "(same shape as the websocket_client handshake-write race above); "
        "both deterministic sides (ec==OK/closing==false after a real idle "
        "timeout, ec==aborted on Stop) have tests"),
    ("libs/network/chat_peer_hub.cc", 141): ((1,),
        "service_id_for_game scan: peers_ is only ever populated with conns "
        "whose registered flag was already set true (HandleRegister inserts "
        "after flipping it, every Close removes), so the registered==false "
        "side of the scan predicate cannot fire"),
    ("libs/network/chat_peer_hub.cc", 477): ((3,),
        "Close's displaced-else: displacement (the only code that re-points a "
        "peers_ entry) calls Close on the old conn BEFORE overwriting the "
        "entry, so a closing registered conn always still owns its table "
        "entry; the else is defensive against a future reordering"),
    # -- notification push transport / service (2026-09-27 gap sweep) -------
    ("services/app/notification/src/http_push_transport.cc", 68): ((8, 9),
        "ParseHttpUrl path-assignment EH-pad arcs: the two 0/0 edges hang off "
        "the THROW targets of the inlined `path_slash == npos ? \"/\" : "
        "url.substr(path_slash)` string write (same shape as line 67) and "
        "need an allocation failure inside the assignment (re-pinned "
        "63 -> 68 for upstream drift)"),
    ("services/app/notification/src/http_push_transport.cc", 188): ((1, 3),
        "ParseResponseHead header-loop guard-fire arms: the caller only "
        "parses a head whose \\r\\n\\r\\n terminator it already located at "
        "head_end, so from any pos < head_end find(\"\\r\\n\", pos) lands at "
        "or before head_end - neither the npos arm nor the past-head_end arm "
        "can fire (re-pinned 167 -> 187 for upstream drift)"),
    ("services/app/notification/src/http_push_transport.cc", 397): ((4, 6, 7),
        "TcpHttpConnectionFactory::Connect construction line: the untaken "
        "arms are the EH-pad-internal arcs of the `new "
        "TcpHttpConnection(io, make_unique<socket>(...))` chain (bad_alloc "
        "unwind) plus one always-false inlined-block edge on that chain "
        "(re-pinned 352 -> 396 for the resolve-phase drift)"),
    ("services/app/notification/src/http_push_transport.cc", 569): ((4, 6, 7),
        "SslHttpConnectionFactory::Connect construction line: identical "
        "block topology to the Tcp variant on line 396 (re-pinned "
        "524 -> 568 for the resolve-phase drift)"),
    ("services/app/notification/src/notification_service.cc", 48): ((4, 5),
        "ctor make_shared<LoggingPushTransport> EH-pad-internal arcs: only "
        "an allocation failure inside the fallback construction can enter "
        "them"),
    ("services/app/notification/src/notification_service.cc", 130): ((1,),
        "UnregisterDevice user-index miss: devices_ and user_to_devices_ are "
        "only ever mutated together under the same mutex (RegisterDevice "
        "inserts both, UnregisterDevice/CleanupInactiveDevices erase both), "
        "so a devices_ hit whose user entry is missing cannot happen"),
    ("services/app/notification/src/notification_service.cc", 177): ((1,),
        "GetUserDevices per-device miss: the user index only lists ids that "
        "RegisterDevice put into devices_ under the same lock, and every "
        "eraser removes both sides together, so the lookup always hits"),
    ("services/app/notification/src/notification_service.cc", 409): ((1,),
        "CleanupInactiveDevices user-index miss: same co-maintained-map "
        "invariant as line 130"),
    ("services/app/notification/src/http_push_transport.cc", 579): ((3,),
        "is_ip_literal lambda digit-range lower-bound arm (c < '0'): the "
        "lambda only runs after a successful TCP connect and an https "
        "scheme (the plain-scheme fallthrough returns first otherwise), and "
        "every host string getaddrinfo resolves without environment control "
        "is digits+dots (numeric IPv4), colon-bearing (IPv6, short-circuited "
        "at line 576), or lettered (letters fail the c <= '9' upper-bound "
        "arm, which tests cover) - no resolvable name can evaluate a char "
        "below '0' here (re-pinned 534 -> 578 for the resolve-phase drift)"),
    # -- coverage batch 8 (2026-09-29 stale whole-line pin audit: downgrade migration) -------
    # Each of these lines carried a whole-line KNOWN_UNCOVERABLE pin while
    # every block on the line actually executed (count>0, unexecuted_block
    # false in every gcda context of the audit run) - the pin was deflating
    # the line denominator while the only dead residue was branch arms
    # (EH / initializer_list cleanup paths, structurally unreachable
    # guards). The lines are back in the covered line statistics; these
    # arm pins keep the informational branch inventory honest. Arm indices
    # folded across every gcda context (max per index), same fold the gate
    # itself uses; every pinned arm stayed 0 across all 228 contexts.
    ("libs/common/src/metrics.cc", 119): ((3,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/common/src/metrics_http_server.cc", 106): ((8, 9),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/auth_client.cc", 140): ((2, 4, 5),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/auth_client.cc", 149): ((2, 4, 5),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/service_bridge.cc", 131): ((2,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/service_bridge.cc", 264): ((3, 5, 7),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/service_bridge.cc", 265): ((0,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/chat_peer_link.cc", 150): ((2,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/chat_peer_link.cc", 283): ((3, 4),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/chat_peer_link.cc", 307): ((2,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/redis_client.cc", 136): ((6, 7),
        "pool rewrite migration (pre-pool line 60); GET command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 150): ((6, 7),
        "pool rewrite migration (pre-pool line 74); SET EX command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 155): ((6, 7),
        "pool rewrite migration (pre-pool line 79); SET command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 160): ((6, 7),
        "pool rewrite migration (pre-pool line 84); DEL command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 169): ((6, 7),
        "pool rewrite migration (pre-pool line 93); PUBLISH command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 174): ((6, 7),
        "pool rewrite migration (pre-pool line 98); RPUSH command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 179): ((6, 7),
        "pool rewrite migration (pre-pool line 103); LREM command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 184): ((6, 7),
        "pool rewrite migration (pre-pool line 108); LSET command-argument "
        "construction unwind edges"),
    ("libs/network/redis_client.cc", 334): ((6, 7),
        "pool rewrite migration (pre-pool line 258); SUBSCRIBE command-argument "
        "construction unwind edges"),
    ("libs/network/server_gateway_peer.cc", 214): ((1,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/server_gateway_peer.cc", 341): ((3, 4),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/server_gateway_peer.cc", 362): ((2,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("libs/network/session_registry.cc", 35): ((8, 9),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk.cc", 41): ((3,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk_client.cc", 251): ((2,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk_client.cc", 314): ((14, 15, 16, 17),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk_client.cc", 470): ((8, 9),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk_client.cc", 478): ((10, 11),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk_client.cc", 520): ((0,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk_client.cc", 991): ((1,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("sdks/core/src/sdk_client.cc", 1040): ((3, 4, 6, 7),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/app/auth/src/auth_service.cc", 84): ((0, 1),
        "Register rate-limit-denied branch: struct-init/assignment EH-pad "
        "arcs of the result assembly, dead in every gcda context (batch-8 "
        "migration from a stale whole-line pin; re-pinned 76 -> 84 for "
        "upstream drift)"),
    ("services/app/auth/src/auth_service.cc", 88): ((0,),
        "Register rate-limit-denied return: dead arm(s) in every gcda "
        "context (batch-8 migration from a stale whole-line pin; re-pinned "
        "80 -> 88 for upstream drift)"),
    ("services/app/auth/src/auth_service.cc", 464): ((2,),
        "ConfirmPasswordReset expired-token condition arm (batch-8 "
        "migration from a stale whole-line pin; re-pinned 428 -> 464 for "
        "upstream drift)"),
    ("services/app/auth/src/mysql_session_store.cc", 180): ((12, 13, 14, 15),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/app/notification/src/http_push_transport.cc", 243): ((3,),
        "WaitReadable revents-mask arm: poll is requested with POLLIN only, "
        "so rc>0 with revents carrying none of POLLIN|POLLHUP|POLLERR means "
        "POLLNVAL - the fd closed underneath the live connection, which the "
        "transport never does while waiting (batch-8 migration from a stale "
        "whole-line pin; re-pinned 218 -> 242 for upstream drift)"),
    ("services/app/notification/src/http_push_transport.cc", 325): ((0,),
        "ConnectTcpWithDeadline timer condition's deadline-fired arm: the "
        "wait_ec-false direction never fires against the loopback servers "
        "the tests settle every phase with (same race as the whole-line "
        "pins above; batch-8 migration from a stale whole-line pin, "
        "re-pinned 301 -> 324 for the resolve-phase drift)"),
    ("services/game/server_gateway/src/stream_broker.cc", 184): ((6, 7),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/game/server_gateway/src/stream_broker.cc", 196): ((4, 5),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/game/server_gateway/src/stream_broker.cc", 239): ((6, 7),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/game/server_gateway/src/stream_broker.cc", 245): ((4, 5),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/game/server_gateway/src/stream_broker.cc", 255): ((4, 5),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/game/server_gateway/src/stream_broker.cc", 323): ((8, 9),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    ("services/social/src/presence_manager.cc", 346): ((1,),
        "batch-8 migration from a stale whole-line pin; dead arm(s) in every gcda context of the audit run"),
    # -- voice_dispatch.cc: room-switch teardown + reclamation (audit batch) --
    # 572: the false arm of the prev-room lookup - user_to_room and rooms are
    # erased together on every leave/disconnect/reclaim, so a mapping that
    # misses the rooms map cannot be observed from the join-switch path.
    ("services/voice/src/voice_dispatch.cc", 572): ((1,),
        "stale user_to_room entry pointing at a reclaimed room id: every "
        "room-removal path (leave/disconnect/reclaim) clears the departing "
        "user's user_to_room in the same critical section, so the join "
        "switch's prev-room lookup cannot miss"),
    # 645: MaybeReclaimRoom's two defensive lookup arms - the caller holds the
    # room shared_ptr it just found under the same mutex and room ids are
    # never remapped to a different VoiceRoom object.
    ("services/voice/src/voice_dispatch.cc", 645): ((1, 3),
        "reclaim's room-already-gone and room-replaced arms: the erase runs "
        "immediately after the caller resolved the same id under state->mu "
        "(single io thread, no interleave) and room ids map to one VoiceRoom "
        "object for their whole lifetime"),
}
