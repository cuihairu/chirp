package chirp.mobile.protocol

import chirp.chat.Chat
import chirp.common.Common
import chirp.gateway.Gateway
import com.google.protobuf.ByteString
import java.util.concurrent.CompletableFuture

/**
 * Word-filter delivery sync: the Android face of the word-filter delivery
 * protocol ("word-filter delivery protocol" in
 * docs/design-notes/word_filter.md, MsgID 2245-2247). It holds one hot-swap
 * [WordFilter] internally: it is rebuilt as soon as FETCH_RESP / UPDATE_NOTIFY
 * payloads arrive, so the send-side precheck follows the server lexicon.
 * [loadLocal] (the former WordFilterLoader face) is demoted to a fallback:
 * the first server lexicon (version >= 1) takes over; when the server replies
 * with version 0 (no lexicon installed) the precheck is cleared — the client
 * is never stricter than the server.
 *
 * Version gate: any payload with version <= the local version is treated as
 * out-of-order/duplicate delivery and ignored. record is a server-only audit
 * semantic; the client does no precheck (pass-through).
 *
 * Threading contract: notify callbacks run on the connection thread, fetch
 * runs on the caller's thread; [inner] and [version] use @Volatile for
 * read-modify-write, so the two payload paths differ by at most one round
 * (the next round always converges).
 */
class WordFilterSync(
    private val conn: ChatConnection,
    private val timeoutMs: Long = DEFAULT_TIMEOUT_MS,
) : MessageInterceptor {

    @Volatile
    private var inner: WordFilter? = null

    @Volatile
    private var version: Long = 0

    private var unsubscribe: (() -> Unit)? = null

    /** The currently active server lexicon version; 0 = none seen yet (the local fallback does not change it). */
    val currentVersion: Long get() = version

    /** Current term count of the precheck (server lexicon or local fallback). */
    val wordCount: Int get() = inner?.wordCount ?: 0

    /** Subscribe to UPDATE_NOTIFY. Call once after a successful login. */
    fun start() {
        unsubscribe = conn.onNotify(Gateway.MsgID.WORD_FILTER_UPDATE_NOTIFY) { body ->
            val notify = try {
                Chat.WordFilterUpdateNotify.parseFrom(body)
            } catch (_: Exception) {
                return@onNotify // bad payload: ignore; the next fetch re-aligns
            }
            apply(notify.lexicon)
        }
    }

    fun stop() {
        unsubscribe?.invoke()
        unsubscribe = null
    }

    /**
     * Conditional GET. Never throws (timeout/disconnect/non-OK all complete
     * with false): the proposal requires that a sync failure not propagate to
     * the UI — the fallback lexicon stays in effect, and the next connection
     * fetches again.
     */
    fun fetch(): CompletableFuture<Boolean> =
        conn.request(
            MsgSpecs.wordFilterFetch,
            Chat.WordFilterFetchRequest.newBuilder().setKnownVersion(version).build(),
            timeoutMs,
        )
            .thenApply { resp ->
                if (resp.code != Common.ErrorCode.OK) {
                    false
                } else {
                    apply(resp.lexicon)
                    true
                }
            }
            .exceptionally { false }

    /**
     * Local file fallback: lexicon lines in server format (the former
     * WordFilterLoader input). It does not touch [version]; the first server
     * lexicon takes over as usual.
     */
    @JvmOverloads
    fun loadLocal(
        lines: List<String>,
        policy: WordFilterPolicy = WordFilterPolicy.REPLACE,
        replacement: String = "**",
    ) {
        inner = WordFilter(
            WordFilterOptions(
                terms = WordFilter.parseWordLexicon(lines),
                policy = policy,
                replacement = replacement,
            ),
        )
    }

    /** With no lexicon active (server disabled or record), pass content through unchanged. */
    override fun onBeforeSend(request: Chat.SendMessageRequest): Chat.SendMessageRequest? {
        val current = inner ?: return request
        val original = request.content.toStringUtf8()
        val result = current.filter(original)
        if (!result.allowed) return null // null = blocked (pipeline turns it into RequestError.BLOCKED)
        if (result.content == original) return request
        return request.toBuilder()
            .setContent(ByteString.copyFromUtf8(result.content))
            .build()
    }

    private fun apply(lex: Chat.WordFilterLexicon) {
        if (lex.version <= version) return
        version = lex.version
        inner = if (!lex.enabled || lex.policy == Chat.WordFilterDeliveryPolicy.WORD_FILTER_POLICY_RECORD) {
            null
        } else {
            WordFilter(
                WordFilterOptions(
                    terms = WordFilter.parseWordLexicon(lex.lexicon.split('\n')),
                    policy = if (lex.policy == Chat.WordFilterDeliveryPolicy.WORD_FILTER_POLICY_REJECT) {
                        WordFilterPolicy.REJECT
                    } else {
                        WordFilterPolicy.REPLACE
                    },
                    replacement = lex.replacement.ifEmpty { "**" },
                ),
            )
        }
    }

    private companion object {
        const val DEFAULT_TIMEOUT_MS = 10_000L
    }
}
