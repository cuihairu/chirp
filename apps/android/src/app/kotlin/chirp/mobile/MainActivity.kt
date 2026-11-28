package chirp.mobile

import android.content.Intent
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.Button
import android.widget.EditText
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import chirp.chat.Chat
import chirp.common.Common
import chirp.gateway.Gateway
import chirp.mobile.protocol.ChatConnection
import chirp.mobile.protocol.ChatPipeline
import chirp.mobile.protocol.ConnState
import chirp.mobile.protocol.DeviceRegistrar
import chirp.mobile.protocol.MemoryMessageStore
import chirp.mobile.protocol.OkHttpTransport
import chirp.mobile.protocol.OfflineSendQueue
import chirp.mobile.protocol.PushTokenHub
import chirp.mobile.protocol.PushTokenSource
import chirp.mobile.protocol.RequestError
import chirp.mobile.protocol.SendOptions
import chirp.mobile.protocol.WordFilterSync
import chirp.mobile.push.PlatformPushTokenSource
import okhttp3.OkHttpClient
import java.io.File
import java.util.UUID
import java.util.concurrent.TimeUnit

/**
 * M4 dev shell: the M3 login/DM surface rewired onto the [ChatPipeline] —
 * command routing, interceptor (word filter) rewrite, the local
 * [MemoryMessageStore] archive and an [OfflineSendQueue] that replays sends
 * attempted while the link was down on the next reconnect.
 *
 * Assumptions (decided autonomously for this non-interactive shell, same as
 * M3): the host is fixed to ws://10.0.2.2:7001 — inside the Android emulator
 * 10.0.2.2 is the alias for the host machine's loopback, matching the dart
 * side's dev default; a configurable host can come later when testing on real
 * devices. The lexicon source is the delivered one as authoritative
 * ([WordFilterSync], word-filter delivery protocol 2245-2247, fetch after
 * successful login plus UPDATE_NOTIFY hot reload);
 * filesDir/word_filter.txt (server format: one word per line, # comments) is
 * demoted to a fallback.
 */
class MainActivity : AppCompatActivity() {

    private val main = Handler(Looper.getMainLooper())
    private val okClient = OkHttpClient.Builder()
        .pingInterval(0, TimeUnit.MILLISECONDS) // heartbeat belongs to the protocol layer; don't let okhttp fire its own ping frames
        .readTimeout(0, TimeUnit.MILLISECONDS) // the WebSocket long-lived connection is not bound by the read timeout
        .build()

    private var conn: ChatConnection? = null
    private var pipeline: ChatPipeline? = null
    private var offlineQueue: OfflineSendQueue? = null
    private var wordFilterSync: WordFilterSync? = null
    private var pushRegistrar: DeviceRegistrar? = null

    /**
     * FCM token refresh arm: the push leg's onNewToken fans out here via
     * [PushTokenHub]; while logged in it re-registers on the existing
     * connection with the fresh token (the server's RegisterDevice does a
     * create-or-update keyed on device_id, so overwriting the same key swaps
     * the token). It is serialized back onto the main thread to avoid racing
     * the registrar against a login-driven connection swap; when logged out
     * there is no listener, and the next login registers the latest token
     * anyway.
     */
    private val pushTokenRefresh = PushTokenHub.Listener { token ->
        main.post { reRegisterForPush(token) }
    }

    /**
     * Send-side lexicon precheck: the delivered source (word-filter delivery
     * protocol, fetch after successful login plus UPDATE_NOTIFY hot reload) is
     * authoritative; filesDir/word_filter.txt (server format) is demoted to a
     * fallback — with no file or while logged out, messages pass through here,
     * and the server still enforces its own filtering.
     */
    private fun freshWordFilterSync(conn: ChatConnection): WordFilterSync =
        WordFilterSync(conn).also { sync ->
            val lexicon = File(filesDir, LEXICON_FILE)
            if (lexicon.isFile) {
                val lines = lexicon.readLines()
                sync.loadLocal(lines)
            }
            sync.start()
        }

    private lateinit var userInput: EditText
    private lateinit var peerInput: EditText
    private lateinit var loginBtn: Button
    private lateinit var sendBtn: Button
    private lateinit var statusView: TextView
    private lateinit var chatView: TextView
    private lateinit var messageInput: EditText

    private val chatLog = StringBuilder()
    private var selfId: String? = null

    /** Same as auth.dart on the dart side: a random UUID is persisted on first generation and reported at login. */
    private fun deviceId(): String {
        val prefs = getPreferences(MODE_PRIVATE)
        prefs.getString(KEY_DEVICE_ID, null)?.let { return it }
        val fresh = UUID.randomUUID().toString()
        prefs.edit().putString(KEY_DEVICE_ID, fresh).apply()
        return fresh
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        userInput = findViewById(R.id.user_input)
        peerInput = findViewById(R.id.peer_input)
        loginBtn = findViewById(R.id.login_btn)
        sendBtn = findViewById(R.id.send_btn)
        statusView = findViewById(R.id.status_view)
        chatView = findViewById(R.id.chat_view)
        messageInput = findViewById(R.id.message_input)

        loginBtn.setOnClickListener { login() }
        sendBtn.setOnClickListener { send() }

        // Push receive side (P5): idempotent notification channel setup +
        // API 33+ runtime permission + cold start with a deep link
        // (notification taps after the process was killed go through onCreate).
        ChirpNotifications.ensureChannel(this)
        ChirpNotifications.requestPermission(this)
        handleRouteIntent(intent)
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        // singleTask: taps while the app is alive arrive here (no instance recreation).
        handleRouteIntent(intent)
    }

    override fun onResume() {
        super.onResume()
        ActiveChannel.key = activeChannelKey()
    }

    override fun onPause() {
        super.onPause()
        // The foreground verdict only counts "currently viewed": clear on going
        // to the background and hand banner presentation back to the system.
        ActiveChannel.key = null
    }

    /** The session key of the currently open session: this shell has only the private-chat surface, so a non-empty peer counts as viewing that DM. */
    private fun activeChannelKey(): String? {
        val self = selfId ?: return null
        val peer = peerInput.text.toString().trim()
        if (peer.isEmpty() || peer == self) return null
        return "p:" + listOf(self, peer).sorted().joinToString("|")
    }

    /**
     * Notification-tap deep link: the key has already passed the
     * [chirp.mobile.protocol.PushRouteParser] structural gate, so this only
     * navigates. This shell has only the private-chat surface — a DM key
     * backfills the peer into the input (the next send enters that session);
     * a group key has no session surface, so it is only logged, not guessed
     * for navigation.
     */
    private fun handleRouteIntent(intent: Intent?) {
        val key = intent?.getStringExtra(ChirpNotifications.EXTRA_ROUTE_KEY) ?: return
        if (key.startsWith("g:")) {
            appendLine("[push] 群消息 $key（本壳无群会话面）")
            return
        }
        val peer = key.removePrefix("p:").split('|')
            .firstOrNull { it != (selfId ?: "") }
        if (peer != null) {
            peerInput.setText(peer)
            appendLine("[push] 打开会话 $peer")
        }
        ActiveChannel.key = activeChannelKey()
    }

    override fun onDestroy() {
        super.onDestroy()
        PushTokenHub.removeListener(pushTokenRefresh)
        pushRegistrar = null
        pipeline?.stop()
        wordFilterSync?.stop()
        conn?.disconnect()
        conn = null
        pipeline = null
        offlineQueue = null
        wordFilterSync = null
        okClient.dispatcher.executorService.shutdown()
        okClient.connectionPool.evictAll()
    }

    private fun login() {
        val userId = userInput.text.toString().trim()
        if (userId.isEmpty()) {
            toast("先填 user id")
            return
        }
        loginBtn.isEnabled = false
        setStatus("connecting…")

        // Every login gets a fresh connection (if an old one exists, discard and disconnect it).
        pipeline?.stop()
        conn?.disconnect()

        // transportFactory is not the last parameter, so a trailing lambda would bind to scheduler; it must be named.
        val fresh = ChatConnection(
            url = DEV_HOST,
            transportFactory = { url -> OkHttpTransport(url, okClient) },
        )
        conn = fresh
        val freshPipeline = ChatPipeline(
            conn = fresh,
            selfId = { this.selfId ?: "" },
            deviceId = ::deviceId,
        )
        pipeline = freshPipeline
        freshPipeline.store = MemoryMessageStore()
        val sync = freshWordFilterSync(fresh)
        wordFilterSync = sync
        freshPipeline.interceptor = sync
        freshPipeline.addListener(shellListener())
        // Replay offline sends after a successful reconnect.
        val queue = OfflineSendQueue(
            send = { options, content -> freshPipeline.send(options, content) },
        )
        offlineQueue = queue
        wireMessageAcks(fresh)

        fresh.connect()
            .thenCompose {
                freshPipeline.start()
                freshPipeline.login(userId)
            }
            .whenComplete({ code, err ->
                main.post {
                    when {
                        err != null -> {
                            setStatus("login failed: ${err.cause ?: err}")
                            loginBtn.isEnabled = true
                        }
                        code != Common.ErrorCode.OK -> {
                            setStatus("login rejected: $code")
                            loginBtn.isEnabled = true
                        }
                        else -> {
                            selfId = userId
                            setStatus("logged in as $userId")
                            sendBtn.isEnabled = true
                            loginBtn.isEnabled = true
                            registerForPush(fresh, userId)
                            // Lexicon delivery: fetch once right after a successful login;
                            // failures are silent and the fallback lexicon stays in effect,
                            // later hot reloads arrive via UPDATE_NOTIFY.
                            wordFilterSync?.fetch()
                        }
                    }
                }
            })
    }

    /**
     * M3.5: register the push target after a successful login (device plane,
     * app_gateway 5201). Whether the token is real depends on a build switch
     * (-PchirpPush=true goes through Firebase; the default build always gets
     * null), but registration itself always runs — aligned with the dart
     * device_api degradation: an empty token is still registered, and push
     * delivery degrades to server-side log delivery. On login success the
     * [pushTokenRefresh] listener is also attached: if the FCM token refreshes
     * during the session it re-registers with the new token (see
     * [reRegisterForPush]).
     */
    private fun registerForPush(conn: ChatConnection, userId: String) {
        val registrar = DeviceRegistrar(
            conn = conn,
            deviceId = ::deviceId,
            appVersion = runCatching {
                packageManager.getPackageInfo(packageName, 0).versionName
            }.getOrNull() ?: "",
            osVersion = { android.os.Build.VERSION.RELEASE },
            deviceName = { "${android.os.Build.MANUFACTURER} ${android.os.Build.MODEL}" },
        )
        pushRegistrar = registrar
        // A re-login swaps the registrar: remove the old listener before adding
        // the new one, to avoid a doubled fan-out.
        PushTokenHub.removeListener(pushTokenRefresh)
        PushTokenHub.addListener(pushTokenRefresh)
        registrar.register(userId, PlatformPushTokenSource(this))
            .whenComplete { code, err ->
                main.post {
                    when {
                        err != null -> appendLine("[device reg] failed: $err")
                        code != Common.ErrorCode.OK -> appendLine("[device reg] rejected: $code")
                        else -> appendLine("[device reg] registered for push")
                    }
                }
            }
    }

    /** Token-refresh re-registration: only effective while logged in ([pushRegistrar] is non-null only after login). */
    private fun reRegisterForPush(token: String) {
        val registrar = pushRegistrar ?: return
        val user = selfId ?: return
        registrar.register(user, PushTokenSource { onResult -> onResult(token) })
            .whenComplete { code, err ->
                main.post {
                    when {
                        err != null -> appendLine("[device reg] refresh failed: $err")
                        code != Common.ErrorCode.OK -> appendLine("[device reg] refresh rejected: $code")
                        else -> appendLine("[device reg] token refreshed")
                    }
                }
            }
    }

    private fun shellListener() = object : chirp.mobile.protocol.ChatEventListener {
        override fun onConnectionStateChanged(state: ConnState) {
            main.post {
                when (state) {
                    ConnState.WAITING_RECONNECT -> setStatus("connection lost — reconnecting…")
                    ConnState.CONNECTED -> if (selfId != null) setStatus("connected as $selfId")
                    ConnState.KICKED -> {
                        setStatus("kicked by another login")
                        sendBtn.isEnabled = false
                    }
                    else -> {}
                }
            }
        }

        override fun onKicked(reason: String) {
            main.post { appendLine("[kicked] $reason") }
        }

        override fun onMessageReceived(message: Chat.ChatMessage) {
            main.post { appendLine("[${message.senderId} → me] ${message.content.toStringUtf8()}") }
        }
    }

    /** Render an ack for CHAT_MESSAGE_NOTIFY (the mandatory receipt when supportsMessageAck=true). */
    private fun wireMessageAcks(conn: ChatConnection) {
        conn.onNotify(Gateway.MsgID.CHAT_MESSAGE_NOTIFY) { body ->
            val msg = try {
                Chat.ChatMessage.parseFrom(body)
            } catch (_: Exception) {
                return@onNotify
            }
            // The ack comes before rendering: if the server receives no ack
            // within 10s it rolls the delivery back into the offline queue.
            // deliveryId is the subject of a single delivery (each retry copy
            // is its own entry, matched exactly by the server; empty means the
            // first delivery, which the server handles compatibly by messageId).
            runCatching {
                conn.send(
                    Gateway.MsgID.MESSAGE_ACK,
                    Chat.MessageAck.newBuilder()
                        .setMessageId(msg.messageId)
                        .setDeliveryId(msg.deliveryId)
                        .setUserId(selfId ?: "")
                        .setReceivedAt(System.currentTimeMillis())
                        .build()
                        .toByteArray(),
                )
            }
        }
    }

    private fun send() {
        val userId = selfId ?: return
        val peer = peerInput.text.toString().trim()
        if (peer.isEmpty()) {
            toast("先填对方 user id")
            return
        }
        val content = messageInput.text.toString()
        if (content.isEmpty()) return
        messageInput.setText("")
        val options = SendOptions(
            channelType = Chat.ChannelType.PRIVATE,
            receiverId = peer,
        )
        val sent = pipeline?.send(options, content)
        if (sent == null) {
            toast("尚未登录")
            return
        }
        sent.whenComplete({ resp, err ->
            // Exceptions on a CompletableFuture chain are not wrapped in
            // ExecutionException; err is the original exception.
            val clientId = "${userId}:${content.hashCode()}"
            when {
                err is RequestError && err.kind == RequestError.Kind.CLOSED -> {
                    // Link down: enqueue for offline, replayed by onReconnected after reconnecting.
                    offlineQueue?.enqueue(clientId, options, content)
                    main.post { appendLine("[queued offline] $content") }
                }
                err != null -> main.post { appendLine("[!] send failed: $err") }
                else -> main.post { appendLine("[me → $peer] ${resp.code}") }
            }
        })
        wireOfflineFlushOnReconnect()
    }

    private var flushWired = false

    private fun wireOfflineFlushOnReconnect() {
        val conn = this.conn ?: return
        if (flushWired) return
        flushWired = true
        conn.onReconnected {
            val queue = offlineQueue
            if (queue != null && queue.size() > 0) {
                queue.flush().whenComplete { confirmed, _ ->
                    main.post {
                        if (confirmed > 0) appendLine("[offline replay] $confirmed sent")
                    }
                }
            }
        }
    }

    private fun setStatus(text: String) {
        statusView.text = text
    }

    private fun appendLine(line: String) {
        chatLog.append(line).append('\n')
        chatView.text = chatLog
    }

    private fun toast(text: String) {
        Toast.makeText(this, text, Toast.LENGTH_SHORT).show()
    }

    private companion object {
        /** Emulator host-loopback alias: 7001 = chat gateway dev port. */
        const val DEV_HOST = "ws://10.0.2.2:7001"
        const val KEY_DEVICE_ID = "device_id"
        const val LEXICON_FILE = "word_filter.txt"
    }
}
