package chirp.mobile

import android.content.ContentValues
import android.content.Context
import android.database.sqlite.SQLiteDatabase
import android.database.sqlite.SQLiteOpenHelper
import chirp.chat.Chat
import chirp.mobile.protocol.MessageStore
import com.google.protobuf.ByteString

/**
 * SQLite archive behind the pipeline's [MessageStore] seam. The reference
 * MemoryMessageStore dies with the process, which is why a relogin lost the
 * whole conversation surface; these rows live in app-private storage and
 * survive logout, process death and reboots. Private DM channel ids are
 * pair-scoped so other accounts' rows never surface in this device's reads;
 * guild ids are group-scoped on purpose (one group, one history).
 *
 * Read tracking is real here (unlike the memory store): markRead is the
 * server's "read up to this message" shape — everything at or below the
 * target row flips to read, getUnreadCount counts the rest. This is local
 * state only (the wire markRead is a separate pipeline concern; no receipts
 * are claimed).
 *
 * save() is idempotent on the full-row signature, so a redelivery of an
 * identical message cannot double the rows; the server-fetched GET_HISTORY
 * page is read-only UI material and deliberately never lands here.
 *
 * Lives in the app shell (not the protocol module) because it needs
 * android.database; the protocol module stays pure JVM.
 */
class SQLiteMessageStore(
    context: Context,
    private val maxPerChannel: Int = 200,
) : MessageStore {

    private val helper = object : SQLiteOpenHelper(context, DB_NAME, null, DB_VERSION) {
        override fun onCreate(db: SQLiteDatabase) {
            db.execSQL(
                "CREATE TABLE messages (" +
                    "message_id TEXT NOT NULL DEFAULT '', " +
                    "channel_type INTEGER NOT NULL, " +
                    "channel_id TEXT NOT NULL, " +
                    "sender_id TEXT NOT NULL, " +
                    "receiver_id TEXT NOT NULL, " +
                    "msg_type INTEGER NOT NULL, " +
                    "content BLOB NOT NULL, " +
                    "timestamp INTEGER NOT NULL, " +
                    "reply_to TEXT NOT NULL DEFAULT '', " +
                    "read INTEGER NOT NULL DEFAULT 0, " +
                    "UNIQUE(channel_type, channel_id, sender_id, timestamp, msg_type, content))",
            )
            db.execSQL(
                "CREATE INDEX idx_messages_channel ON messages(channel_type, channel_id, timestamp)",
            )
        }

        override fun onUpgrade(db: SQLiteDatabase, oldVersion: Int, newVersion: Int) {
            // No released schema yet: recreate rather than migrate.
            db.execSQL("DROP TABLE IF EXISTS messages")
            onCreate(db)
        }
    }

    private val lock = Any()

    override fun save(message: Chat.ChatMessage) {
        synchronized(lock) {
            helper.writableDatabase.insertWithOnConflict(
                "messages",
                null,
                ContentValues().apply {
                    put("message_id", message.messageId)
                    put("channel_type", message.channelTypeValue)
                    put("channel_id", message.channelId)
                    put("sender_id", message.senderId)
                    put("receiver_id", message.receiverId)
                    put("msg_type", message.msgTypeValue)
                    put("content", message.content.toByteArray())
                    put("timestamp", message.timestamp)
                    put("reply_to", message.replyToMessageId)
                },
                SQLiteDatabase.CONFLICT_IGNORE,
            )
            evictBeyondCap(message.channelTypeValue, message.channelId)
        }
    }

    override fun load(
        channelType: Chat.ChannelType,
        channelId: String,
        limit: Int,
        beforeTimestamp: Long,
    ): List<Chat.ChatMessage> {
        if (limit <= 0) return emptyList()
        synchronized(lock) {
            val selection = "channel_type=? AND channel_id=?" +
                if (beforeTimestamp > 0) " AND timestamp<?" else ""
            val args = buildList {
                add(channelType.number.toString())
                add(channelId)
                if (beforeTimestamp > 0) add(beforeTimestamp.toString())
            }
            helper.writableDatabase.query(
                "messages", PROJECTION, selection, args.toTypedArray(),
                null, null, "timestamp DESC, rowid DESC", limit.toString(),
            ).use { cursor ->
                val out = ArrayList<Chat.ChatMessage>(cursor.count)
                while (cursor.moveToNext()) out.add(rowToMessage(cursor))
                return out
            }
        }
    }

    /**
     * The newest message of every stored channel, newest channel first — the
     * conversation-registry seed for a fresh login (this protocol has no
     * server-side conversation index; the archive is the only survivor).
     */
    fun latestPerChannel(): List<Chat.ChatMessage> {
        synchronized(lock) {
            data class Newest(val type: Int, val id: String, val ts: Long)
            val channels = ArrayList<Newest>()
            helper.writableDatabase.query(
                "messages",
                arrayOf("channel_type", "channel_id", "MAX(timestamp) AS ts"),
                null, null, "channel_type, channel_id", null, "ts DESC", null,
            ).use { cursor ->
                while (cursor.moveToNext()) {
                    channels.add(Newest(cursor.getInt(0), cursor.getString(1), cursor.getLong(2)))
                }
            }
            val out = ArrayList<Chat.ChatMessage>(channels.size)
            for (channel in channels) {
                val type = Chat.ChannelType.forNumber(channel.type) ?: continue
                load(type, channel.id, 1).firstOrNull()?.let { out.add(it) }
            }
            return out
        }
    }

    override fun cleanup(olderThanMs: Long) {
        synchronized(lock) {
            helper.writableDatabase.delete(
                "messages", "timestamp<?", arrayOf((System.currentTimeMillis() - olderThanMs).toString()),
            )
        }
    }

    override fun reconcileSent(
        channelType: Chat.ChannelType,
        channelId: String,
        senderId: String,
        clientTimestamp: Long,
        messageId: String,
        serverTimestamp: Long,
    ) {
        if (clientTimestamp <= 0 || serverTimestamp <= 0 || clientTimestamp == serverTimestamp) return
        synchronized(lock) {
            helper.writableDatabase.execSQL(
                "UPDATE messages SET timestamp=?, message_id=? WHERE channel_type=? AND channel_id=? " +
                    "AND sender_id=? AND timestamp=?",
                arrayOf(
                    serverTimestamp.toString(),
                    messageId,
                    channelType.number.toString(),
                    channelId,
                    senderId,
                    clientTimestamp.toString(),
                ),
            )
        }
    }

    /** Local read state only; no receipts are sent or claimed. */
    override fun markRead(channelType: Chat.ChannelType, channelId: String, messageId: String) {
        if (messageId.isEmpty()) return
        synchronized(lock) {
            helper.writableDatabase.execSQL(
                "UPDATE messages SET read=1 WHERE channel_type=? AND channel_id=? AND timestamp<=" +
                    "(SELECT MAX(timestamp) FROM messages WHERE channel_type=? AND channel_id=? " +
                    "AND message_id=?)",
                arrayOf(
                    channelType.number.toString(),
                    channelId,
                    channelType.number.toString(),
                    channelId,
                    messageId,
                ),
            )
        }
    }

    override fun getUnreadCount(channelType: Chat.ChannelType, channelId: String): Int {
        synchronized(lock) {
            return helper.writableDatabase.compileStatement(
                "SELECT COUNT(*) FROM messages WHERE channel_type=? AND channel_id=? AND read=0",
            ).also { stmt ->
                stmt.bindLong(1, channelType.number.toLong())
                stmt.bindString(2, channelId)
            }.simpleQueryForLong().toInt()
        }
    }

    /** Oldest-first eviction beyond the cap, same shape as the memory store. */
    private fun evictBeyondCap(channelType: Int, channelId: String) {
        if (maxPerChannel <= 0) return
        val db = helper.writableDatabase
        val count = db.compileStatement(
            "SELECT COUNT(*) FROM messages WHERE channel_type=? AND channel_id=?",
        ).also { stmt ->
            stmt.bindLong(1, channelType.toLong())
            stmt.bindString(2, channelId)
        }.simpleQueryForLong()
        if (count <= maxPerChannel) return
        db.execSQL(
            "DELETE FROM messages WHERE channel_type=? AND channel_id=? AND rowid NOT IN " +
                "(SELECT rowid FROM messages WHERE channel_type=? AND channel_id=? " +
                "ORDER BY timestamp DESC, rowid DESC LIMIT ?)",
            arrayOf(channelType.toString(), channelId, channelType.toString(), channelId, maxPerChannel.toString()),
        )
    }

    private fun rowToMessage(cursor: android.database.Cursor): Chat.ChatMessage =
        Chat.ChatMessage.newBuilder()
            .setMessageId(cursor.getString(COL_MESSAGE_ID))
            .setSenderId(cursor.getString(COL_SENDER_ID))
            .setReceiverId(cursor.getString(COL_RECEIVER_ID))
            .setChannelType(Chat.ChannelType.forNumber(cursor.getInt(COL_CHANNEL_TYPE))
                ?: Chat.ChannelType.PRIVATE)
            .setChannelId(cursor.getString(COL_CHANNEL_ID))
            .setMsgType(Chat.MsgType.forNumber(cursor.getInt(COL_MSG_TYPE)) ?: Chat.MsgType.TEXT)
            .setContent(ByteString.copyFrom(cursor.getBlob(COL_CONTENT)))
            .setTimestamp(cursor.getLong(COL_TIMESTAMP))
            .setReplyToMessageId(cursor.getString(COL_REPLY_TO))
            .build()

    companion object {
        private const val DB_NAME = "chirp_messages.db"
        private const val DB_VERSION = 2

        // message_id stays empty on pre-ack stored copies and is adopted with
        // the server clock by reconcileSent; loads hand back whatever the row
        // carries.
        private val PROJECTION = arrayOf(
            "message_id", "sender_id", "receiver_id", "channel_type", "channel_id",
            "msg_type", "content", "timestamp", "reply_to",
        )
        private const val COL_MESSAGE_ID = 0
        private const val COL_SENDER_ID = 1
        private const val COL_RECEIVER_ID = 2
        private const val COL_CHANNEL_TYPE = 3
        private const val COL_CHANNEL_ID = 4
        private const val COL_MSG_TYPE = 5
        private const val COL_CONTENT = 6
        private const val COL_TIMESTAMP = 7
        private const val COL_REPLY_TO = 8
    }
}
