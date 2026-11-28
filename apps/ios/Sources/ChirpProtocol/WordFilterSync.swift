import ChirpProtos
import Foundation

/// Word-filter delivery sync: the iOS/macOS face of the word-filter delivery
/// protocol (docs/design-notes/word_filter.md, "word filter delivery protocol",
/// MsgID 2245-2247). Holds a hot-swappable `WordFilter`: it is rebuilt as soon
/// as a FETCH_RESP / UPDATE_NOTIFY payload arrives, and send-side pre-checks
/// follow the server lexicon. The local-text fallback from
/// `WordFilterLoader.load` is a backstop: the first server lexicon
/// (version >= 1) takes over; when the server replies with version 0 (no
/// lexicon installed), the pre-check is cleared — the client is never stricter
/// than the server.
///
/// Version gate: any payload with a version <= the local version is treated as
/// out-of-order/duplicate delivery and ignored. record is server-side audit
/// semantics only; the client does not pre-check (it passes content through).
public final class WordFilterSync: MessageInterceptor {
    private let conn: ChatConnection
    private let timeoutMs: Int64

    private let mutex = NSLock()
    private var inner: WordFilter?
    private var version: Int64 = 0
    private var unsubscribe: (() -> Void)?

    public init(conn: ChatConnection, timeoutMs: Int64 = 10_000) {
        self.conn = conn
        self.timeoutMs = timeoutMs
    }

    deinit {
        stop()
    }

    /// Current effective server lexicon version; 0 = none seen yet (the local fallback does not change it).
    public var currentVersion: Int64 {
        mutex.lock(); defer { mutex.unlock() }
        return version
    }

    /// Current pre-check word count (server lexicon or local fallback).
    public var wordCount: Int {
        mutex.lock(); defer { mutex.unlock() }
        return inner?.wordCount ?? 0
    }

    /// Subscribe to UPDATE_NOTIFY. Call once after a successful login.
    public func start() {
        unsubscribe = conn.onNotify(msgId: .wordFilterUpdateNotify) { [weak self] body in
            guard let self else { return }
            let notify: Chirp_Chat_WordFilterUpdateNotify
            do {
                notify = try Chirp_Chat_WordFilterUpdateNotify(serializedBytes: body)
            } catch {
                return // malformed payload: ignore, the next fetch will realign
            }
            self.apply(notify.lexicon)
        }
    }

    public func stop() {
        mutex.lock()
        let off = unsubscribe
        unsubscribe = nil
        mutex.unlock()
        off?()
    }

    /// Local-file fallback: lexicon text in the server format (the input to
    /// `WordFilterLoader.load`). Does not touch the version; the first server
    /// lexicon takes over as usual. Splits lines on \n only — the parser itself
    /// trims a trailing \r (matching Kotlin/the server).
    public func loadLocal(text: String, policy: WordFilterPolicy = .replace, replacement: String = "**") {
        let filter = WordFilter(options: WordFilterOptions(
            terms: WordFilter.parseWordLexicon(text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)),
            policy: policy,
            replacement: replacement))
        mutex.lock()
        inner = filter
        mutex.unlock()
    }

    /// Conditional GET. Never throws after resolution (timeout/disconnect/non-OK
    /// are all false): the proposal says a sync failure is not surfaced to the
    /// UI — the fallback lexicon stays in effect and is re-pulled on the next
    /// connection.
    public func fetch() -> Promise<Bool> {
        let known = currentVersion
        let request = Chirp_Chat_WordFilterFetchRequest.with { $0.knownVersion = known }
        return conn.request(
            spec: MsgSpecs.wordFilterFetch,
            body: request,
            timeoutMs: timeoutMs
        ).handle { [weak self] value, error in
            guard let self, error == nil, let resp = value, resp.code == Chirp_Common_ErrorCode.ok else {
                return false
            }
            self.apply(resp.lexicon)
            return true
        }
    }

    /// Passes content through unchanged when no lexicon is in effect (server disabled or record).
    public func onBeforeSend(
        _ request: Chirp_Chat_SendMessageRequest
    ) throws -> Chirp_Chat_SendMessageRequest? {
        mutex.lock()
        let current = inner
        mutex.unlock()
        guard let current else { return request }
        let original = String(decoding: request.content, as: UTF8.self)
        let result = current.filter(original)
        if !result.allowed { return nil } // nil = intercept (pipeline turns it into blocked)
        if result.content == original { return request }
        var rewritten = request
        rewritten.content = Data(result.content.utf8)
        return rewritten
    }

    private func apply(_ lexicon: Chirp_Chat_WordFilterLexicon?) {
        guard let lexicon else { return }
        mutex.lock()
        guard lexicon.version > self.version else {
            mutex.unlock()
            return
        }
        self.version = lexicon.version
        // record is server-side audit semantics only — the client does not
        // pre-check; with enabled=false the server does not filter, so clear the
        // local one (to prevent false blocks from a local lexicon stricter than
        // the server).
        if !lexicon.enabled || lexicon.policy == .wordFilterPolicyRecord {
            inner = nil
            mutex.unlock()
            return
        }
        let policy: WordFilterPolicy =
            lexicon.policy == .wordFilterPolicyReject ? .reject : .replace
        let replacement = lexicon.replacement.isEmpty ? "**" : lexicon.replacement
        inner = WordFilter(options: WordFilterOptions(
            terms: WordFilter.parseWordLexicon(lexicon.lexicon.split(separator: "\n").map(String.init)),
            policy: policy,
            replacement: replacement))
        mutex.unlock()
    }
}
