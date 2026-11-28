package chirp.mobile.protocol

/**
 * Sensitive-word precheck: behavior aligned with the server's
 * chirp::chat::WordFilter and the dart WordFilterInterceptor
 * (word_filter.dart) — lexicon format, ASCII case-insensitive substring
 * matching, and replace semantics that mask hits then rebuild. Only the send
 * side is filtered: received content is trusted to have been handled by the
 * server under its own policy. Instances are immutable once constructed and
 * safe for concurrent reuse.
 *
 * The four-platform shared algorithm spec (including design tradeoffs and
 * known limits) lives in docs/design-notes/word_filter.md; change the spec
 * first, then sync all four implementations.
 */
enum class WordFilterPolicy { REPLACE, REJECT }

class WordFilterOptions(
    val terms: List<String> = emptyList(),
    val policy: WordFilterPolicy = WordFilterPolicy.REPLACE,
    val replacement: String = "**",
)

class WordFilter(options: WordFilterOptions) {
    /** lower-cased, deduplicated, sorted. */
    val terms: List<String> = parseWordLexicon(options.terms)
    private val policy: WordFilterPolicy = options.policy
    private val replacement: String = options.replacement

    val wordCount: Int get() = terms.size

    /**
     * replace: on a hit, returns the rewritten content; with no hit returns
     * null (the caller passes the content through unchanged).
     * reject: a hit returns null meaning blocked; a miss returns the content
     * unchanged.
     */
    fun filter(content: String): FilterResult {
        val lowered = asciiLower(content)
        val masked = maskHits(lowered) ?: return FilterResult(allowed = true, content = content)
        if (policy == WordFilterPolicy.REJECT) {
            return FilterResult(allowed = false, content = content)
        }
        return FilterResult(allowed = true, content = rebuild(content, masked))
    }

    /** null = no hit; otherwise a per-code-unit mask of the hit intervals. */
    private fun maskHits(lowered: String): BooleanArray? {
        if (terms.isEmpty()) return null
        val masked = BooleanArray(lowered.length)
        var hit = false
        for (term in terms) {
            // Terms are never empty: parseWordLexicon drops blank lines.
            var pos = lowered.indexOf(term)
            while (pos >= 0) {
                hit = true
                for (i in pos until pos + term.length) masked[i] = true
                pos = lowered.indexOf(term, pos + term.length)
            }
        }
        return if (hit) masked else null
    }

    /** Consecutive hits collapse into a single replacement; unmasked characters keep their original case. */
    private fun rebuild(content: String, masked: BooleanArray): String {
        val out = StringBuilder()
        var i = 0
        while (i < masked.size) {
            if (masked[i]) {
                out.append(replacement)
                while (i < masked.size && masked[i]) i++
            } else {
                out.append(content[i])
                i++
            }
        }
        return out.toString()
    }

    data class FilterResult(val allowed: Boolean, val content: String)

    companion object {
        /** Parse line by line in the server lexicon file format (one word per line, `#` starts a comment, blank lines ignored). The trim set matches the server: spaces and CR/LF, excluding tab and other whitespace. */
        fun parseWordLexicon(lines: List<String>): List<String> {
            val unique = LinkedHashSet<String>()
            for (raw in lines) {
                var term = raw.trimEnd(' ', '\r', '\n').trimStart(' ')
                if (term.isEmpty() || term.startsWith("#")) continue
                unique.add(asciiLower(term))
            }
            return unique.sorted()
        }

        /** Fold only ASCII case, byte-for-byte identical to the server's ToLower (default C locale); UTF-8 multi-byte sequences are unaffected, matching by code unit. */
        fun asciiLower(text: String): String {
            val out = StringBuilder(text.length)
            for (c in text) {
                val code = c.code
                out.append(if (code in 0x41..0x5a) (code + 0x20).toChar() else c)
            }
            return out.toString()
        }
    }
}
