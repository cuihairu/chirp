using System;
using System.Collections.Generic;

namespace Chirp.Sdk
{
    /// <summary>In-memory local archive (aligned with the C++ reference implementation's MemoryMessageStore):
    /// bucketed by (channelType, channelId) with tail insertion, evicting oldest beyond the cap; Load collects from the tail,
    /// so it is naturally newest-first. No read tracking—MarkRead is a no-op,
    /// GetUnreadCount is always 0 (inherited interface default). All methods are locked and callable from any thread.</summary>
    public sealed class MemoryMessageStore : IMessageStore
    {
        private readonly object _gate = new object();
        private readonly int _maxPerChannel;
        private readonly Dictionary<string, List<Chirp.Chat.ChatMessage>> _channels =
            new Dictionary<string, List<Chirp.Chat.ChatMessage>>();

        /// <param name="maxPerChannel">Per-channel cap; the oldest is evicted beyond it. 0 = no limit.</param>
        public MemoryMessageStore(int maxPerChannel = 200)
        {
            _maxPerChannel = maxPerChannel;
        }

        public void Save(Chirp.Chat.ChatMessage message)
        {
            if (message == null) return;
            var key = Key(message.ChannelType, message.ChannelId);
            lock (_gate)
            {
                if (!_channels.TryGetValue(key, out var bucket))
                {
                    bucket = new List<Chirp.Chat.ChatMessage>();
                    _channels[key] = bucket;
                }
                // Snapshot: the caller may reuse/mutate the object after Save (C++ copies by value),
                // so the bucket must store a copy; otherwise later mutations would pollute the in-memory history.
                bucket.Add(message.Clone());
                if (_maxPerChannel > 0 && bucket.Count > _maxPerChannel)
                {
                    bucket.RemoveAt(0);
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

        public void Cleanup(long olderThanTimestamp)
        {
            lock (_gate)
            {
                foreach (var bucket in _channels.Values)
                {
                    bucket.RemoveAll(m => m.Timestamp < olderThanTimestamp);
                }
            }
        }

        private static string Key(Chirp.Chat.ChannelType type, string channelId)
            => (int)type + "|" + channelId;
    }
}
