using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;

namespace Chirp.Sdk
{
    /// <summary>The two client-side dispositions for a sensitive-word hit. There is no Record: logging for review is
    /// the server's job (the server-side WordFilter already implements the three-tier policy); the client precheck's job
    /// is only to keep dirty words from leaving—either rewrite or block.</summary>
    public enum WordFilterPolicy
    {
        /// <summary>Rewrites hit spans to Replacement (consecutive hits collapse into one replacement).</summary>
        Replace,
        /// <summary>Reject on hit: OnBeforeSend returns false and the SDK reports Blocked.</summary>
        Reject,
    }

    public class WordFilterOptions
    {
        /// <summary>Term set, case-insensitive; normalized to lowercase and deduplicated at construction.</summary>
        public IReadOnlyCollection<string> Terms { get; set; } = Array.Empty<string>();
        public WordFilterPolicy Policy { get; set; } = WordFilterPolicy.Replace;
        public string Replacement { get; set; } = "**";
    }

    /// <summary>Sensitive-word precheck interceptor: behavior aligned with the server-side chirp::chat::WordFilter
    /// (lexicon format, ASCII case-insensitive substring matching, and the mask-then-rebuild replacement semantics),
    /// wrapped around IMessageInterceptor's send hooks to rewrite/block before the message leaves.
    /// Filters the send side only: received content trusts the server to have applied its own policy. Terms is immutable after construction,
    /// and OnBeforeSend may be called concurrently read-only.</summary>
    public sealed class WordFilterInterceptor : IMessageInterceptor
    {
        private readonly string[] _terms;   // lower-cased, deduplicated, sorted
        private readonly WordFilterOptions _options;

        /// <param name="options">Lexicon and policy; the term set is immutable afterwards.</param>
        public WordFilterInterceptor(WordFilterOptions options)
        {
            _options = options;
            _terms = ParseLexicon(options.Terms);
        }

        public int WordCount => _terms.Length;

        /// <summary>Parses line by line following the server lexicon file format (one word per line, lines starting with # are comments, blank lines
        /// ignored). The game feeds in the bundled lexicon resource line by line, so client and server
        /// can share the same lexicon.</summary>
        public static string[] ParseLexicon(IEnumerable<string> lines)
        {
            var unique = new SortedSet<string>();
            foreach (var raw in lines)
            {
                var term = raw.Trim(' ', '\r', '\n');
                if (term.Length == 0 || term[0] == '#')
                {
                    continue;
                }
                unique.Add(AsciiLower(term));
            }
            return unique.ToArray();
        }

        /// <summary>kReplace: on a hit, write the rewritten content back into the request and let it through;
        /// no hit, pass through unchanged. kReject: on a hit, return false (the caller gets
        /// RequestError(Blocked))。</summary>
        public bool OnBeforeSend(Chirp.Chat.SendMessageRequest request)
        {
            var rewritten = Filter(request.Content.ToStringUtf8(), out var hit);
            if (hit == FilterHit.Replaced)
            {
                request.Content = Google.Protobuf.ByteString.CopyFrom(
                    Encoding.UTF8.GetBytes(rewritten));
            }
            return hit != FilterHit.Blocked;
        }

        private enum FilterHit { Pass, Replaced, Blocked }

        private string Filter(string content, out FilterHit hit)
        {
            if (_terms.Length == 0)
            {
                hit = FilterHit.Pass;
                return content;
            }
            var lowered = AsciiLower(content);
            var hitStarts = new List<int>();
            foreach (var term in _terms)
            {
                var pos = lowered.IndexOf(term, StringComparison.Ordinal);
                while (pos >= 0)
                {
                    hitStarts.Add(pos);
                    pos = lowered.IndexOf(term, pos + term.Length, StringComparison.Ordinal);
                }
            }
            if (hitStarts.Count == 0)
            {
                hit = FilterHit.Pass;
                return content;
            }
            if (_options.Policy == WordFilterPolicy.Reject)
            {
                hit = FilterHit.Blocked;
                return content;
            }

            // Replace: mask each hit span and rebuild—consecutive hits collapse into one
            // replacement, and non-hit characters keep their original casing (same as the server).
            var masked = new bool[lowered.Length];
            foreach (var term in _terms)
            {
                var pos = lowered.IndexOf(term, StringComparison.Ordinal);
                while (pos >= 0)
                {
                    for (var i = pos; i < pos + term.Length; i++)
                    {
                        masked[i] = true;
                    }
                    pos = lowered.IndexOf(term, pos + term.Length, StringComparison.Ordinal);
                }
            }
            var filtered = new StringBuilder(content.Length);
            for (var i = 0; i < lowered.Length;)
            {
                if (masked[i])
                {
                    filtered.Append(_options.Replacement);
                    while (i < lowered.Length && masked[i])
                    {
                        i++;
                    }
                }
                else
                {
                    filtered.Append(content[i]);
                    i++;
                }
            }
            hit = FilterHit.Replaced;
            return filtered.ToString();
        }

        /// <summary>Folds ASCII casing only, byte-for-byte identical to the server's ToLower (default C locale);
        /// UTF-8 multibyte sequences are unaffected, and matching per character (UTF-16 code unit,
        /// identical to byte order within the BMP) still holds.</summary>
        private static string AsciiLower(string text)
        {
            var builder = new StringBuilder(text.Length);
            foreach (var c in text)
            {
                builder.Append(c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c);
            }
            return builder.ToString();
        }
    }
}
