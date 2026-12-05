package chirp.mobile

import android.content.Intent
import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.RecyclerView
import chirp.chat.Chat
import chirp.common.Common
import chirp.mobile.databinding.ActivityChatBinding
import chirp.mobile.databinding.ItemMessageMineBinding
import chirp.mobile.databinding.ItemMessageTheirsBinding
import chirp.mobile.protocol.RequestError
import chirp.mobile.protocol.SendOptions
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter

/**
 * Chat window (design 02): bubbles (mine = accent right, theirs = surface
 * left), history from the in-process archive, live appends through the
 * session listener, read-marking on open and while visible. Offline sends
 * queue and replay on reconnect — the console's wire behavior, kept.
 *
 * Wire markRead and a read-tracking store land together later: today the
 * read mark is local-only (MemoryMessageStore reports 0 unread, like the
 * dart reference), so the sessions-list pill stays honest rather than
 * claiming server-side receipts. Presence subtitle and per-message
 * interactions (reply/react/edit) land with their own commits.
 */
class ChatActivity : AppCompatActivity() {

    private lateinit var binding: ActivityChatBinding
    private val messages = ArrayList<Chat.ChatMessage>()
    private val adapter = MessageAdapter()
    private var removeListener: (() -> Unit)? = null
    private var historyFetchGeneration = 0
    private var historyFetchInFlight = false

    private val channelId: String by lazy { intent.getStringExtra(EXTRA_CHANNEL_ID) ?: "" }
    private val isGroup: Boolean by lazy { intent.getBooleanExtra(EXTRA_IS_GROUP, false) }
    private val conversationTitle: String by lazy { intent.getStringExtra(EXTRA_TITLE) ?: "" }

    private val channelType: Chat.ChannelType
        get() = if (isGroup) Chat.ChannelType.GUILD else Chat.ChannelType.PRIVATE

    private val session: ChirpSession get() = chirpSession

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityChatBinding.inflate(layoutInflater)
        setContentView(binding.root)

        binding.chatTitle.text = conversationTitle
        binding.chatAvatar.bind(conversationTitle)
        binding.backBtn.setOnClickListener { finish() }
        if (isGroup) {
            // Group header opens the settings screen (design 10 entry point).
            val open = View.OnClickListener {
                startActivity(
                    Intent(this, GroupSettingsActivity::class.java)
                        .putExtra(GroupSettingsActivity.EXTRA_GROUP_ID, channelId)
                        .putExtra(GroupSettingsActivity.EXTRA_GROUP_NAME, conversationTitle),
                )
            }
            binding.chatTitle.setOnClickListener(open)
            binding.chatAvatar.setOnClickListener(open)
        }

        val layout = LinearLayoutManager(this)
        layout.stackFromEnd = true // newest at the bottom, list opens scrolled
        binding.messagesList.layoutManager = layout
        binding.messagesList.adapter = adapter
        binding.messagesList.addOnScrollListener(object : RecyclerView.OnScrollListener() {
            override fun onScrolled(view: RecyclerView, dx: Int, dy: Int) {
                // Scrolling toward the oldest rows: within a few rows of the
                // top, ask the server for the page above what is rendered.
                if (dy >= 0) return
                val manager = binding.messagesList.layoutManager as LinearLayoutManager
                val first = manager.findFirstVisibleItemPosition()
                if (first <= PAGE_EDGE) fetchMissingHistory(keepViewport = true)
            }
        })

        binding.sendBtn.setOnClickListener { send() }

        // Session gone (kicked elsewhere / process reuse): the home shell
        // owns re-login, nothing to show here.
        if (session.selfId == null) {
            finish()
        }
    }

    override fun onResume() {
        super.onResume()
        reload()
        // Open on screen = not notification-worthy (desktop shouldNotifyFor parity).
        session.setVisibleChannel(channelType, channelId)
        removeListener = session.addListener(object : ChirpSession.Listener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                if (message.channelId != channelId ||
                    message.channelTypeValue != channelType.number
                ) {
                    return // other conversations keep feeding the sessions list
                }
                messages.add(message)
                adapter.notifyItemInserted(messages.size - 1)
                binding.messagesList.scrollToPosition(messages.size - 1)
                markNewestRead()
            }
        })
    }

    override fun onPause() {
        super.onPause()
        session.setVisibleChannel(null, null)
        removeListener?.invoke()
        removeListener = null
    }

    private fun reload() {
        messages.clear()
        historyFetchGeneration++
        // A stale in-flight page belongs to the dropped generation; the flag
        // is this generation's now.
        historyFetchInFlight = false
        // Store loads are newest-first; the list renders oldest→newest.
        val loaded = session.pipeline?.loadHistory(channelType, channelId, HISTORY_LIMIT)
            .orEmpty()
            .reversed()
        messages.addAll(loaded)
        adapter.notifyDataSetChanged()
        // stackFromEnd anchors the layout at the newest row on its own; a
        // manual scrollToPosition here races the pending anchor and can leave
        // the list wedged short of the bottom.
        markNewestRead()
        fetchMissingHistory(keepViewport = false)
    }

    /**
     * The local archive never holds the channel's whole history (fresh
     * install, cap eviction, another device's traffic), so fill the missing
     * part from the server: nothing local → the newest page; otherwise only
     * rows strictly older than the archive's oldest row. That boundary is
     * exact — live-received rows carry the server timestamp natively and sent
     * rows adopt it on the send ack (MessageStore.reconcileSent) — so the
     * server page cannot contain a row the archive already renders.
     *
     * keepViewport=false is the conversation-open fill (land on the newest
     * row); keepViewport=true is the scroll-to-top page load (anchor the
     * first visible row so the content grows above, not under the thumb).
     * The in-flight flag keeps the scroll listener from stacking requests;
     * a reload() meanwhile bumps the generation and the stale callback
     * drops without touching either flag.
     */
    private fun fetchMissingHistory(keepViewport: Boolean) {
        if (historyFetchInFlight) return
        val before = messages.firstOrNull()?.timestamp ?: 0L
        val generation = historyFetchGeneration
        historyFetchInFlight = true
        session.fetchHistory(channelType, channelId, HISTORY_LIMIT, before)?.whenComplete { page, err ->
            runOnUiThread {
                if (generation != historyFetchGeneration) return@runOnUiThread
                historyFetchInFlight = false
                if (isFinishing || err != null || page.isEmpty()) return@runOnUiThread
                val anchor = (binding.messagesList.layoutManager as LinearLayoutManager)
                    .findFirstVisibleItemPosition()
                // The gateway hands the page oldest-first; prepend in place.
                messages.addAll(0, page)
                adapter.notifyDataSetChanged()
                if (keepViewport && anchor != RecyclerView.NO_POSITION) {
                    // Same content back under the same viewport spot; without
                    // this the prepend shoves the rows under the thumb down.
                    (binding.messagesList.layoutManager as LinearLayoutManager)
                        .scrollToPositionWithOffset(anchor + page.size, 0)
                }
                // keepViewport=false (conversation open): stackFromEnd already
                // lands the layout on the newest row.
                markNewestRead()
            }
        }
    }

    private fun markNewestRead() {
        val last = messages.lastOrNull() ?: return
        if (last.messageId.isNotEmpty()) {
            session.markRead(channelType, channelId, last.messageId)
        }
    }

    private fun send() {
        val content = binding.messageInput.text.toString().trim()
        if (content.isEmpty()) return
        val self = session.selfId ?: return
        val options = if (isGroup) {
            SendOptions(Chat.ChannelType.GUILD, channelId = channelId)
        } else {
            SendOptions(Chat.ChannelType.PRIVATE, receiverId = conversationTitle)
        }
        binding.messageInput.setText("")
        val clientId = "$self:${content.hashCode()}"
        val sent = session.send(options, content)
        if (sent == null) {
            binding.messageInput.setText(content)
            return
        }
        sent.whenComplete { resp, err ->
            runOnUiThread {
                when {
                    err is RequestError && err.kind == RequestError.Kind.CLOSED -> {
                        // Dead link: offline queue replays on reconnect.
                        session.offlineQueue?.enqueue(clientId, options, content)
                        session.noteLocalSend(channelType, channelId, content)
                        toast(getString(R.string.chat_error_queued))
                    }
                    err != null -> fail(content)
                    resp.code == Common.ErrorCode.OK -> {
                        // Pipeline archived its own copy; refresh from it and
                        // mirror the preview into the sessions registry.
                        session.noteLocalSend(channelType, channelId, content)
                        reload()
                    }
                    else -> fail(content)
                }
            }
        }
    }

    private fun fail(content: String) {
        binding.messageInput.setText(content) // give the draft back
        toast(getString(R.string.chat_error_send_failed))
    }

    private fun toast(text: String) {
        Toast.makeText(this, text, Toast.LENGTH_SHORT).show()
    }

    private inner class MessageAdapter : RecyclerView.Adapter<RecyclerView.ViewHolder>() {

        override fun getItemCount(): Int = messages.size

        override fun getItemViewType(position: Int): Int =
            if (messages[position].senderId == session.selfId) 0 else 1

        override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): RecyclerView.ViewHolder {
            val inflater = LayoutInflater.from(parent.context)
            return if (viewType == 0) {
                MineHolder(ItemMessageMineBinding.inflate(inflater, parent, false))
            } else {
                TheirsHolder(ItemMessageTheirsBinding.inflate(inflater, parent, false))
            }
        }

        override fun onBindViewHolder(holder: RecyclerView.ViewHolder, position: Int) {
            val message = messages[position]
            when (holder) {
                is MineHolder -> holder.bind(message)
                is TheirsHolder -> holder.bind(message, isGroup)
            }
        }
    }

    private class MineHolder(
        private val binding: ItemMessageMineBinding,
    ) : RecyclerView.ViewHolder(binding.root) {
        private val timeFormat = DateTimeFormatter.ofPattern("HH:mm")
        private val zone: ZoneId = ZoneId.systemDefault()

        fun bind(message: Chat.ChatMessage) {
            binding.msgText.text = message.content.toStringUtf8()
            binding.msgTime.text = timeFormat.format(Instant.ofEpochMilli(message.timestamp).atZone(zone))
        }
    }

    private class TheirsHolder(
        private val binding: ItemMessageTheirsBinding,
    ) : RecyclerView.ViewHolder(binding.root) {
        private val timeFormat = DateTimeFormatter.ofPattern("HH:mm")
        private val zone: ZoneId = ZoneId.systemDefault()

        fun bind(message: Chat.ChatMessage, group: Boolean) {
            binding.msgSender.visibility = if (group) ViewGroup.VISIBLE else ViewGroup.GONE
            binding.msgSender.text = message.senderId
            binding.msgText.text = message.content.toStringUtf8()
            binding.msgTime.text = timeFormat.format(Instant.ofEpochMilli(message.timestamp).atZone(zone))
        }
    }

    companion object {
        const val EXTRA_CHANNEL_ID = "channelId"
        const val EXTRA_IS_GROUP = "isGroup"
        const val EXTRA_TITLE = "title"
        private const val HISTORY_LIMIT = 50

        /** Start pulling the page above while the oldest rows are this close. */
        private const val PAGE_EDGE = 4
    }
}
