using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using Google.Protobuf;

namespace Chirp.Sdk
{
    /// <summary>File-backed local archive: append-only log + replay on startup, zero external dependencies
    /// (serialization uses the Google.Protobuf runtime the pipeline already carries); a Unity project
    /// can just drop in Runtime/Chirp to compile. Semantics align with MemoryMessageStore (bucketed
    /// newest-first, oldest evicted beyond the cap), plus persistence and read tracking:
    /// - Save appends one [kind|len|payload] record; a process crash loses at most a partial trailing record
    ///   (ignored on replay); already-flushed records are unaffected.
    /// - MarkRead appends a read record; GetUnreadCount = the number of entries in that channel that are "filled in
    ///   by the server with a messageId and not yet marked read" (a send-side local archive has
    ///   an empty messageId and is naturally not counted as unread—consistent with the IMessageStore contract).
    /// - The log only grows: eviction and Cleanup act on the in-memory index first; Cleanup
    ///   and an explicit Compact() atomically rewrite the current in-memory snapshot back to the file (tmp +
    ///   File.Replace); afterwards, evicted/cleaned entries no longer come back. A channel relying on eviction alone
    ///   that has never been Compacted may show evicted old entries after restart—call Compact when
    ///   history needs tightening (rewrite cost O(stock); do not call on hot paths).
    /// - A file whose header is not CHIRPLOG1 (empty file / foreign file) is treated as corrupt: reset to
    ///   an empty archive, without throwing.
    /// All methods are locked and callable from any thread (same as MemoryMessageStore; IO happens
    /// under the lock, acceptable at chat-message frequency).</summary>
    public sealed class FileMessageStore : IMessageStore
    {
        private const string Magic = "CHIRPLOG1";
        private const byte KindMessage = 0x01;
        private const byte KindRead = 0x02;

        private readonly object _gate = new object();
        private readonly string _path;
        private readonly int _maxPerChannel;
        private readonly Dictionary<string, List<Chirp.Chat.ChatMessage>> _channels =
            new Dictionary<string, List<Chirp.Chat.ChatMessage>>();
        private readonly Dictionary<string, HashSet<string>> _reads =
            new Dictionary<string, HashSet<string>>();

        /// <param name="path">Archive file path; created if absent, replayed if present.</param>
        /// <param name="maxPerChannel">Per-channel in-memory cap; the oldest is evicted beyond it. 0 = no limit.</param>
        public FileMessageStore(string path, int maxPerChannel = 200)
        {
            _path = path;
            _maxPerChannel = maxPerChannel;
            Replay();
        }

        public void Save(Chirp.Chat.ChatMessage message)
        {
            if (message == null) return;
            var bytes = message.ToByteArray();
            lock (_gate)
            {
                AppendRecord(KindMessage, bytes);
                var key = Key(message.ChannelType, message.ChannelId);
                if (!_channels.TryGetValue(key, out var bucket))
                {
                    bucket = new List<Chirp.Chat.ChatMessage>();
                    _channels[key] = bucket;
                }
                // Snapshot: the caller may reuse/mutate the object after Save
                // (C++ stores by value); the on-disk record is already a copy.
                bucket.Add(message.Clone());
                if (_maxPerChannel > 0 && bucket.Count > _maxPerChannel)
                {
                    bucket.RemoveAt(0); // in-memory only; Compact() retires it on disk
                }
            }
        }

        public List<Chirp.Chat.ChatMessage> Load(Chirp.Chat.ChannelType type, string channelId,
            int limit, long beforeTimestamp = 0)
        {
            var result = new List<Chirp.Chat.ChatMessage>();
            if (limit <= 0 || channelId == null) return result;
            var key = Key(type, channelId);
            lock (_gate)
            {
                if (!_channels.TryGetValue(key, out var bucket)) return result;
                for (var i = bucket.Count - 1; i >= 0 && result.Count < limit; i--)
                {
                    var message = bucket[i];
                    if (beforeTimestamp == 0 || message.Timestamp < beforeTimestamp)
                    {
                        result.Add(message);
                    }
                }
            }
            return result;
        }

        public void MarkRead(Chirp.Chat.ChannelType type, string channelId, string messageId)
        {
            if (messageId == null || messageId.Length == 0) return;
            var key = Key(type, channelId);
            lock (_gate)
            {
                if (!_reads.TryGetValue(key, out var ids))
                {
                    ids = new HashSet<string>();
                    _reads[key] = ids;
                }
                if (!ids.Add(messageId)) return; // already read: keep the log lean
                AppendRecord(KindRead, Encoding.UTF8.GetBytes(key + "\n" + messageId));
            }
        }

        public int GetUnreadCount(Chirp.Chat.ChannelType type, string channelId)
        {
            if (channelId == null) return 0;
            var key = Key(type, channelId);
            lock (_gate)
            {
                if (!_channels.TryGetValue(key, out var bucket)) return 0;
                _reads.TryGetValue(key, out var ids);
                var unread = 0;
                foreach (var message in bucket)
                {
                    // A send-side local archive has an empty messageId and is naturally not counted as unread.
                    if (message.MessageId.Length > 0 && ids?.Contains(message.MessageId) != true)
                    {
                        unread++;
                    }
                }
                return unread;
            }
        }

        public void Cleanup(long olderThanTimestamp)
        {
            lock (_gate)
            {
                var removed = false;
                foreach (var bucket in _channels.Values)
                {
                    removed |= bucket.RemoveAll(m => m.Timestamp < olderThanTimestamp) > 0;
                }
                if (removed) CompactLocked();
            }
        }

        /// <summary>Atomically rewrite the current in-memory snapshot back to the file (tmp + File.Replace):
        /// afterwards, evicted/cleaned entries no longer come back on replay. Serialized under the lock.</summary>
        public void Compact()
        {
            lock (_gate)
            {
                CompactLocked();
            }
        }

        // ---- internals ------------------------------------------------------

        private void Replay()
        {
            byte[] blob;
            try
            {
                blob = File.Exists(_path) ? File.ReadAllBytes(_path) : Array.Empty<byte>();
            }
            catch (IOException)
            {
                blob = Array.Empty<byte>();
            }

            var offset = 0;
            if (blob.Length >= Magic.Length &&
                Encoding.ASCII.GetString(blob, 0, Magic.Length) == Magic)
            {
                offset = Magic.Length;
                try
                {
                    while (offset + 5 <= blob.Length)
                    {
                        var kind = blob[offset];
                        var length = (int)ReadUInt32(blob, offset + 1);
                        if (kind != KindMessage && kind != KindRead) break;
                        if (offset + 5 + length > blob.Length) break; // truncated tail
                        var payload = new byte[length];
                        Buffer.BlockCopy(blob, offset + 5, payload, 0, length);
                        offset += 5 + length;
                        if (kind == KindMessage)
                        {
                            var message = Chirp.Chat.ChatMessage.Parser.ParseFrom(payload);
                            AddToBucket(message);
                        }
                        else
                        {
                            var line = Encoding.UTF8.GetString(payload);
                            var nl = line.IndexOf('\n');
                            if (nl <= 0) continue;
                            var key = line.Substring(0, nl);
                            var id = line.Substring(nl + 1);
                            if (!_reads.TryGetValue(key, out var ids))
                            {
                                ids = new HashSet<string>();
                                _reads[key] = ids;
                            }
                            ids.Add(id);
                        }
                    }
                }
                catch (InvalidProtocolBufferException)
                {
                    // Corrupt record: keep everything replayed before it.
                }

                // A partial trailing record (half-written at crash) is truncated in place so subsequent appends always
                // land on a clean boundary; complete records are not touched by a single byte.
                if (offset < blob.Length)
                {
                    TruncateTo(offset);
                }
            }

            // Bad header/empty file: lay down a new header; recognized log: only add the missing header.
            if (offset < Magic.Length)
            {
                WriteHeader();
            }
        }

        private void AddToBucket(Chirp.Chat.ChatMessage message)
        {
            var key = Key(message.ChannelType, message.ChannelId);
            if (!_channels.TryGetValue(key, out var bucket))
            {
                bucket = new List<Chirp.Chat.ChatMessage>();
                _channels[key] = bucket;
            }
            bucket.Add(message);
            if (_maxPerChannel > 0 && bucket.Count > _maxPerChannel)
            {
                bucket.RemoveAt(0);
            }
        }

        private void AppendRecord(byte kind, byte[] payload)
        {
            using (var stream = new FileStream(_path, FileMode.Append, FileAccess.Write, FileShare.Read))
            {
                var head = new byte[5];
                head[0] = kind;
                WriteUInt32(head, 1, (uint)payload.Length);
                stream.Write(head, 0, head.Length);
                stream.Write(payload, 0, payload.Length);
            }
        }

        private void WriteHeader()
        {
            var dir = Path.GetDirectoryName(Path.GetFullPath(_path));
            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
            File.WriteAllBytes(_path, Encoding.ASCII.GetBytes(Magic));
        }

        private void TruncateTo(long length)
        {
            try
            {
                using (var stream = new FileStream(_path, FileMode.Open, FileAccess.Write))
                {
                    stream.SetLength(length);
                }
            }
            catch (IOException)
            {
                // If the truncation fails, this session is unaffected: the in-memory index is already a clean prefix, and the partial tail
                // will get another removal attempt on the next Replay.
            }
        }

        private void CompactLocked()
        {
            // Read markers for deleted messages have no reason to exist: drop them first, then flush the snapshot,
            // guaranteeing no dead entries remain in the file after Compact.
            foreach (var key in new List<string>(_reads.Keys))
            {
                if (!_channels.ContainsKey(key))
                {
                    _reads.Remove(key);
                }
            }
            foreach (var entry in _channels)
            {
                if (_reads.TryGetValue(entry.Key, out var ids))
                {
                    var live = new HashSet<string>();
                    foreach (var message in entry.Value)
                    {
                        if (message.MessageId.Length > 0) live.Add(message.MessageId);
                    }
                    ids.IntersectWith(live);
                }
            }

            // Write to a temp file first, then swap atomically: a crash mid-rewrite cannot corrupt the old archive.
            var tmp = _path + ".tmp";
            var dir = Path.GetDirectoryName(Path.GetFullPath(_path));
            if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
            using (var stream = new FileStream(tmp, FileMode.Create, FileAccess.Write))
            {
                var head = Encoding.ASCII.GetBytes(Magic);
                stream.Write(head, 0, head.Length);
                foreach (var entry in _channels)
                {
                    foreach (var message in entry.Value)
                    {
                        WriteRecord(stream, KindMessage, message.ToByteArray());
                    }
                }
                foreach (var entry in _reads)
                {
                    foreach (var id in entry.Value)
                    {
                        WriteRecord(stream, KindRead, Encoding.UTF8.GetBytes(entry.Key + "\n" + id));
                    }
                }
            }
            File.Replace(tmp, _path, null);
        }

        private static void WriteRecord(FileStream stream, byte kind, byte[] payload)
        {
            var head = new byte[5];
            head[0] = kind;
            WriteUInt32(head, 1, (uint)payload.Length);
            stream.Write(head, 0, head.Length);
            stream.Write(payload, 0, payload.Length);
        }

        private static string Key(Chirp.Chat.ChannelType type, string channelId)
            => (int)type + "|" + channelId;

        private static uint ReadUInt32(byte[] buffer, int offset)
            => (uint)(buffer[offset] | (buffer[offset + 1] << 8) |
                      (buffer[offset + 2] << 16) | (buffer[offset + 3] << 24));

        private static void WriteUInt32(byte[] buffer, int offset, uint value)
        {
            buffer[offset] = (byte)value;
            buffer[offset + 1] = (byte)(value >> 8);
            buffer[offset + 2] = (byte)(value >> 16);
            buffer[offset + 3] = (byte)(value >> 24);
        }
    }
}
