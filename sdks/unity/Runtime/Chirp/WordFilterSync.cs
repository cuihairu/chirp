using System;
using System.Collections.Generic;
using System.Threading.Tasks;
using Chirp.Gateway;

namespace Chirp.Sdk
{
    /// <summary>Lexicon distribution sync—the Unity C# plane's lexicon distribution protocol (MsgID 2245-2247),
    /// the same contract across TS/Android/iOS/C++ core: it wraps a hot-swappable
    /// WordFilterInterceptor; FETCH_RESP / UPDATE_NOTIFY payloads rebuild it in place,
    /// so the send-side precheck follows the server lexicon instead of a hand-deployed lexicon file.
    ///
    ///   * Version gate: a lexicon whose Version is <= the applied version is a duplicate or out-of-order delivery;
    ///     ignore it;
    ///   * When Enabled=false (server does not filter) or policy Record (server-side audit only),
    ///     clear the local lexicon and pass through—the client plane is never stricter than the server;
    ///   * FetchAsync failures silently return false (timeouts/disconnects/non-OK all count); per the proposal,
    ///     a failed sync must not bubble up to the UI; the backstop lexicon stays active and is re-fetched on the next connection;
    ///   * LoadLocal keeps the old WordFilterLoader's local backstop surface, with version untouched (0);
    ///     the first server lexicon (version >= 1) supersedes it on arrival.
    ///
    /// Threading model: notify dispatch and RequestAsync continuations come from the client receive pump (thread pool),
    /// while LoadLocal usually runs on the Unity main thread—inner/version are guarded by _gate. Register the
    /// interceptor before ConnectAsync, consistent with the IMessageInterceptor contract:
    ///   var sync = new WordFilterSync(client);
    ///   client.SetMessageInterceptor(sync);
    ///   // after successful login: sync.Start(); await sync.FetchAsync();</summary>
    public sealed class WordFilterSync : IMessageInterceptor
    {
        private readonly ChirpClient _client;
        private readonly object _gate = new object();
        private long _version;
        private WordFilterInterceptor? _inner;
        private Action? _unsubscribe;

        public WordFilterSync(ChirpClient client)
        {
            _client = client;
        }

        /// <summary>Currently active lexicon version; 0 = no server lexicon received yet.</summary>
        public long Version
        {
            get { lock (_gate) return _version; }
        }

        /// <summary>Number of terms currently loaded for the precheck (server lexicon or local backstop).</summary>
        public int WordCount
        {
            get { lock (_gate) return _inner?.WordCount ?? 0; }
        }

        /// <summary>Subscribes to UPDATE_NOTIFY. Call once after login—notify and fetch
        /// both ride on the authenticated session. Repeated Start is idempotent.</summary>
        public void Start()
        {
            lock (_gate)
            {
                if (_unsubscribe != null)
                {
                    return;
                }
            }
            // Subscription registration happens outside the lock; the unsubscribe handle is then stored under the lock—if Stop ran first,
            // the handle is discarded immediately, leaving no dangling subscription.
            var unsub = _client.OnNotify(MsgID.WordFilterUpdateNotify, OnUpdateNotify);
            lock (_gate)
            {
                if (_unsubscribe != null)
                {
                    unsub();
                    return;
                }
                _unsubscribe = unsub;
            }
        }

        /// <summary>Removes the callback before returning (unsubscribe runs outside the lock), preventing mutual waiting with in-flight dispatch;
        /// a later Start re-subscribes.</summary>
        public void Stop()
        {
            Action? unsub;
            lock (_gate)
            {
                unsub = _unsubscribe;
                _unsubscribe = null;
            }
            unsub?.Invoke();
        }

        /// <summary>Conditional GET: pulls the full lexicon carrying the locally known version (when KnownVersion hits,
        /// the response frame's lexicon text is empty and the version gate naturally ignores it). Never throws—disconnect/timeout/
        /// non-OK all return false; blocking is the caller's choice via await, with the timeout governed by
        /// Options.RequestTimeoutMs (overridable).</summary>
        public async Task<bool> FetchAsync(int? timeoutMs = null)
        {
            try
            {
                var request = new Chirp.Chat.WordFilterFetchRequest
                {
                    KnownVersion = Version,
                };
                var response = await _client
                    .RequestAsync(Specs.WordFilterFetch, request, timeoutMs)
                    .ConfigureAwait(false);
                if (response.Code != Chirp.Common.ErrorCode.Ok)
                {
                    return false;
                }
                Apply(response.Lexicon);
                return true;
            }
            catch (Exception)
            {
                // RequestError(Closed/Timeout), response parse failure, or a malformed server reply:
                // a failed sync is not thrown upward; the backstop lexicon stays active.
                return false;
            }
        }

        /// <summary>Local backstop lexicon: supply word lines in the server file format (the old WordFilterLoader
        /// surface). Version is untouched; the first server lexicon supersedes it on arrival.</summary>
        public void LoadLocal(IEnumerable<string> lines,
            WordFilterPolicy policy = WordFilterPolicy.Replace, string? replacement = null)
        {
            var inner = new WordFilterInterceptor(new WordFilterOptions
            {
                Terms = System.Linq.Enumerable.ToArray(lines),  // snapshot: later caller mutations do not flow back
                Policy = policy,
                Replacement = replacement ?? "**",
            });
            lock (_gate)
            {
                _inner = inner;
            }
        }

        /// <summary>Passes through when no lexicon is active (server disabled / audit only).</summary>
        public bool OnBeforeSend(Chirp.Chat.SendMessageRequest request)
        {
            WordFilterInterceptor? inner;
            lock (_gate)
            {
                inner = _inner;
            }
            return inner == null || inner.OnBeforeSend(request);
        }

        private void OnUpdateNotify(byte[] body)
        {
            Chirp.Chat.WordFilterUpdateNotify notify;
            try
            {
                notify = Chirp.Chat.WordFilterUpdateNotify.Parser.ParseFrom(body);
            }
            catch (Exception)
            {
                return;  // malformed notify: ignore, resync on the next fetch.
            }
            Apply(notify.Lexicon);
        }

        /// <summary>Version-gate rebuild: a lexicon whose version is <= the applied version is a duplicate/out-of-order delivery;
        /// ignore it.</summary>
        private void Apply(Chirp.Chat.WordFilterLexicon lexicon)
        {
            if (lexicon.Version <= Version)
            {
                return;
            }
            WordFilterInterceptor? inner;
            if (!lexicon.Enabled ||
                lexicon.Policy == Chirp.Chat.WordFilterDeliveryPolicy.WordFilterPolicyRecord)
            {
                inner = null;  // server-side pre-audit form: the client sets no lexicon, never stricter than the server
            }
            else
            {
                var policy = lexicon.Policy == Chirp.Chat.WordFilterDeliveryPolicy.WordFilterPolicyReject
                    ? WordFilterPolicy.Reject
                    : WordFilterPolicy.Replace;
                inner = new WordFilterInterceptor(new WordFilterOptions
                {
                    Terms = SplitLines(lexicon.Lexicon),
                    Policy = policy,
                    // The server's default replacement is treated as "**" (same on all four sides).
                    Replacement = string.IsNullOrEmpty(lexicon.Replacement) ? "**" : lexicon.Replacement,
                });
            }
            lock (_gate)
            {
                _version = lexicon.Version;
                _inner = inner;  // enabled=false / Record → clear and pass through
            }
        }

        private static string[] SplitLines(string text)
        {
            // Lexicon text is split on '\n' (same as C++ core SplitLines); blank lines/comments/
            // case normalization are left to ParseLexicon.
            var lines = new List<string>();
            var start = 0;
            while (true)
            {
                var pos = text.IndexOf('\n', start);
                if (pos < 0)
                {
                    if (start < text.Length)
                    {
                        lines.Add(text.Substring(start));
                    }
                    break;
                }
                lines.Add(text.Substring(start, pos - start));
                start = pos + 1;
            }
            return lines.ToArray();
        }
    }
}
