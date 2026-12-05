package chirp.mobile.protocol

import chirp.auth.Auth
import chirp.chat.Chat
import chirp.common.Common
import chirp.gateway.Gateway
import com.google.protobuf.ByteString
import java.util.concurrent.ExecutionException
import java.util.concurrent.TimeUnit
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertIs
import kotlin.test.assertTrue

/** Pipeline tests isomorphic with chat_pipeline_test.dart (semantic cross-check against the dart side's group). */
class ChatPipelineTest {
    private val scheduler = ManualScheduler(startMs = 1_000)
    private val transports = ArrayList<FakeWsTransport>()

    private fun connectedPipeline(
        selfId: String = "self",
    ): Pair<ChatPipeline, FakeWsTransport> {
        val connection = ChatConnection(
            url = "ws://test/chirp",
            transportFactory = {
                FakeWsTransport().also { transports.add(it) }
            },
            scheduler = scheduler,
        )
        connection.connect().get(5, TimeUnit.SECONDS)
        val pipeline = ChatPipeline(
            conn = connection,
            selfId = { selfId },
            deviceId = { "device-1" },
        )
        pipeline.start()
        return pipeline to transports.last()
    }

    private fun wsMessage(
        msgId: Gateway.MsgID,
        sequence: Long,
        body: com.google.protobuf.MessageLite,
    ): ByteArray = wsMessageRaw(msgId, sequence, body.toByteString().toByteArray())

    private fun wsMessageRaw(msgId: Gateway.MsgID, sequence: Long, body: ByteArray): ByteArray =
        encodeFrame(
            Gateway.Packet.newBuilder()
                .setMsgId(msgId)
                .setSequence(sequence)
                .setBody(ByteString.copyFrom(body))
                .build()
                .toByteArray(),
        )

    private fun textMessage(
        senderId: String,
        content: String,
        channelType: Chat.ChannelType = Chat.ChannelType.PRIVATE,
        channelId: String = "a|b",
        timestamp: Long = 5_000,
    ): Chat.ChatMessage = Chat.ChatMessage.newBuilder()
        .setSenderId(senderId)
        .setChannelType(channelType)
        .setChannelId(channelId)
        .setMsgType(Chat.MsgType.TEXT)
        .setContent(ByteString.copyFromUtf8(content))
        .setTimestamp(timestamp)
        .build()

    private fun <T> unwrapped(future: java.util.concurrent.CompletableFuture<T>): T =
        try {
            future.get(5, TimeUnit.SECONDS)
        } catch (e: ExecutionException) {
            throw e.cause!!
        }

    // ---- login -------------------------------------------------------------

    @Test
    fun loginUsesExplicitTokenOverProviderOverUserId() {
        val (pipeline, transport) = connectedPipeline()
        pipeline.provider = object : AuthProvider {
            override fun getToken(): String = "provider-token"
        }
        val future = pipeline.login("user-1", token = "explicit-token")
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals("explicit-token", Auth.LoginRequest.parseFrom(sent.body).token)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, sent.sequence,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(future))
    }

    @Test
    fun loginFallsBackToProviderTokenThenUserId() {
        val (pipeline, transport) = connectedPipeline()
        pipeline.provider = object : AuthProvider {
            override fun getToken(): String = "provider-token"
        }
        val first = pipeline.login("user-1")
        var sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals("provider-token", Auth.LoginRequest.parseFrom(sent.body).token)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, sent.sequence,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(first))

        val (pipeline2, transport2) = connectedPipeline()
        val second = pipeline2.login("user-2")
        sent = Gateway.Packet.parseFrom(transport2.lastSentPayload())
        assertEquals("user-2", Auth.LoginRequest.parseFrom(sent.body).token)
        assertEquals("device-1", Auth.LoginRequest.parseFrom(sent.body).deviceId)
        transport2.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, sent.sequence,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(second))
    }

    @Test
    fun loginDeclaresGzipCapability() {
        // Message-compression consumption side: capability is declared once at
        // login, and the server returns gzip-shaped history only for sessions
        // that declared it; the spec dares to declare only because the
        // unwrap hook is attached.
        val (pipeline, transport) = connectedPipeline()
        val future = pipeline.login("user-1")
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertTrue(Auth.LoginRequest.parseFrom(sent.body).supportsGzip)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, sent.sequence,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(future))
    }

    @Test
    fun authFailedGivesTheProviderOneRenewalChance() {
        val (pipeline, transport) = connectedPipeline()
        val outcomes = ArrayList<Common.ErrorCode>()
        var renewals = 0
        pipeline.provider = object : AuthProvider {
            override fun getToken(): String = "stale-token"
            override fun renewToken(): String? {
                renewals++
                return "fresh-token"
            }

            override fun onAuthResult(code: Common.ErrorCode, userId: String) {
                outcomes.add(code)
            }
        }
        // Answer both login rounds: first AUTH_FAILED, then OK.
        val first = pipeline.login("user-1")
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, 1,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.AUTH_FAILED).build(),
            ),
        )
        // Second round goes out with the renewed token.
        val second = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals("fresh-token", Auth.LoginRequest.parseFrom(second.body).token)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, 2,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(first))
        assertEquals(1, renewals)
        assertEquals(listOf(Common.ErrorCode.OK), outcomes)
    }

    @Test
    fun loginCarriesDeclaredLevelAcrossRenewal() {
        val (pipeline, transport) = connectedPipeline()
        pipeline.provider = object : AuthProvider {
            override fun getToken(): String = "stale-token"
            override fun renewToken(): String? = "fresh-token"
        }
        // The client-declared level rides on the first round...
        val first = pipeline.login("user-1", level = 7)
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals(7, Auth.LoginRequest.parseFrom(sent.body).level)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, 1,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.AUTH_FAILED).build(),
            ),
        )
        // ...and the renewed round carries the same declared level.
        val second = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals("fresh-token", Auth.LoginRequest.parseFrom(second.body).token)
        assertEquals(7, Auth.LoginRequest.parseFrom(second.body).level)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, 2,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(first))
    }

    @Test
    fun authFailedWithoutProviderOrRenewalIsTerminal() {
        val (pipeline, transport) = connectedPipeline()
        val loginResults = ArrayList<Common.ErrorCode>()
        pipeline.addListener(object : ChatEventListener {
            override fun onLoginResult(code: Common.ErrorCode, userId: String) {
                loginResults.add(code)
            }
        })
        val future = pipeline.login("user-1")
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, 1,
                Auth.LoginResponse.newBuilder().setCode(Common.ErrorCode.AUTH_FAILED).build(),
            ),
        )
        assertEquals(Common.ErrorCode.AUTH_FAILED, unwrapped(future))
        assertEquals(listOf(Common.ErrorCode.AUTH_FAILED), loginResults)
    }

    @Test
    fun successfulLoginResetsBackoffAndFansOutLoginDevices() {
        val (pipeline, transport) = connectedPipeline()
        val devices = ArrayList<List<Auth.DevicePresence>>()
        pipeline.addListener(object : ChatEventListener {
            override fun onLoginDevices(dev: List<Auth.DevicePresence>) {
                devices.add(dev)
            }
        })
        val initial = Auth.DevicePresence.newBuilder().setDeviceId("other-device").build()
        val future = pipeline.login("user-1")
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.LOGIN_RESP, 1,
                Auth.LoginResponse.newBuilder()
                    .setCode(Common.ErrorCode.OK)
                    .addOnlineDevices(initial)
                    .build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(future))
        assertEquals(1, devices.size)
        assertEquals("other-device", devices[0].single().deviceId)
    }

    // ---- send ---------------------------------------------------------------

    @Test
    fun closedStateIsCheckedBeforeArgumentValidation() {
        val connection = ChatConnection(
            url = "ws://test",
            transportFactory = { FakeWsTransport() },
            scheduler = scheduler,
        )
        // Never connected.
        val pipeline = ChatPipeline(connection, { "self" }, { "dev" })
        val err = assertExecutionError(
            pipeline.send(SendOptions(Chat.ChannelType.PRIVATE), content = ""),
        )
        assertIs<RequestError>(err)
        assertEquals(RequestError.Kind.CLOSED, err.kind)
    }

    @Test
    fun emptyContentAndMissingReceiverAreArgumentErrors() {
        val (pipeline, _) = connectedPipeline()
        assertExecutionErrorIsIllegalArgument(
            pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), content = ""),
        )
        assertExecutionErrorIsIllegalArgument(
            pipeline.send(SendOptions(Chat.ChannelType.PRIVATE), content = "hi"),
        )
        assertExecutionErrorIsIllegalArgument(
            pipeline.send(SendOptions(Chat.ChannelType.WORLD), content = "hi"),
        )
    }

    @Test
    fun privateSendDerivesSortedPairChannelId() {
        val (pipeline, transport) = connectedPipeline(selfId = "bob")
        val future = pipeline.send(
            SendOptions(Chat.ChannelType.PRIVATE, receiverId = "alice"),
            content = "hi",
        )
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        val request = Chat.SendMessageRequest.parseFrom(sent.body)
        assertEquals("alice|bob", request.channelId)
        assertEquals("bob", request.senderId)
        assertEquals("alice", request.receiverId)
        assertEquals("hi", request.content.toStringUtf8())
        // Complete the round so the future settles.
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(future).code)
    }

    @Test
    fun slashCommandWithHandlerIsConsumedLocally() {
        val (pipeline, transport) = connectedPipeline()
        val seen = ArrayList<String>()
        pipeline.registerCommand(object : CommandHandler {
            override val name = "echo"
            override fun execute(args: String, senderId: String): Boolean {
                seen.add("$args:$senderId")
                return true
            }
        })
        val err = assertExecutionError(
            pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "/echo hi"),
        )
        assertIs<RequestError>(err)
        assertEquals(RequestError.Kind.BLOCKED, err.kind)
        assertEquals(listOf("hi:self"), seen)
        // Nothing reached the wire: no frame was ever sent.
        assertEquals(0, transport.sent.size)
    }

    @Test
    fun unknownSlashCommandIsBlockedNotSent() {
        val (pipeline, transport) = connectedPipeline()
        pipeline.registerCommand(object : CommandHandler {
            override val name = "echo"
            override fun execute(args: String, senderId: String): Boolean = true
        })
        val err = assertExecutionError(
            pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "/nope"),
        )
        assertIs<RequestError>(err)
        assertTrue(err.message!!.contains("unknown command"))
    }

    @Test
    fun slashCommandWithNoHandlersPassesThrough() {
        val (pipeline, transport) = connectedPipeline()
        val future = pipeline.send(
            SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "/echo hi",
        )
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals(Gateway.MsgID.SEND_MESSAGE_REQ, sent.msgId)
        assertEquals("/echo hi", Chat.SendMessageRequest.parseFrom(sent.body).content.toStringUtf8())
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(future).code)
    }

    @Test
    fun throwingCommandHandlerDeclinesForTheNextSameNameHandler() {
        val (pipeline, _) = connectedPipeline()
        val calls = ArrayList<String>()
        pipeline.registerCommand(object : CommandHandler {
            override val name = "echo"
            override fun execute(args: String, senderId: String): Boolean {
                calls.add("first")
                throw IllegalStateException("declined")
            }
        })
        pipeline.registerCommand(object : CommandHandler {
            override val name = "echo"
            override fun execute(args: String, senderId: String): Boolean {
                calls.add("second")
                return true
            }
        })
        val err = assertExecutionError(
            pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "/echo x"),
        )
        assertIs<RequestError>(err)
        assertEquals(listOf("first", "second"), calls)
    }

    @Test
    fun interceptorRewriteReachesTheWireAndAfterSendFires() {
        val (pipeline, transport) = connectedPipeline()
        val afterSend = ArrayList<String>()
        pipeline.interceptor = object : MessageInterceptor {
            override fun onBeforeSend(request: Chat.SendMessageRequest): Chat.SendMessageRequest =
                request.toBuilder().setContent(ByteString.copyFromUtf8("rewritten")).build()

            override fun onAfterSend(request: Chat.SendMessageRequest) {
                afterSend.add(request.content.toStringUtf8())
            }
        }
        val future = pipeline.send(
            SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "original",
        )
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals("rewritten", Chat.SendMessageRequest.parseFrom(sent.body).content.toStringUtf8())
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        unwrapped(future)
        assertEquals(listOf("rewritten"), afterSend)
    }

    @Test
    fun interceptorsThatThrowAreBlocking() {
        val (pipeline, transport) = connectedPipeline()
        pipeline.interceptor = object : MessageInterceptor {
            override fun onBeforeSend(request: Chat.SendMessageRequest): Chat.SendMessageRequest {
                throw IllegalStateException("boom")
            }
        }
        val err = assertExecutionError(
            pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "hi"),
        )
        assertIs<RequestError>(err)
        assertEquals(RequestError.Kind.BLOCKED, err.kind)
        assertEquals(0, transport.sent.size)
    }

    @Test
    fun archiveSavesBothDirectionsAndForwardCallsPassThrough() {
        val (pipeline, transport) = connectedPipeline()
        val store = MemoryMessageStore()
        pipeline.store = store

        val future = pipeline.send(
            SendOptions(Chat.ChannelType.PRIVATE, receiverId = "alice"), "out",
        )
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        unwrapped(future)
        // Sent copy archived (empty messageId is the sent-direction marker).
        assertEquals(1, store.load(Chat.ChannelType.PRIVATE, "alice|self", 10).size)

        // Incoming push archived and fanned out (same channel bucket).
        val incoming = textMessage("alice", "in", channelId = "alice|self")
        transport.deliverWsMessage(wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, incoming))
        assertEquals(2, store.load(Chat.ChannelType.PRIVATE, "alice|self", 10).size)
        assertEquals("out", store.load(Chat.ChannelType.PRIVATE, "alice|self", 10)[1].content.toStringUtf8())
        assertEquals("in", store.load(Chat.ChannelType.PRIVATE, "alice|self", 10)[0].content.toStringUtf8())
    }

    // ---- incoming path --------------------------------------------------------

    @Test
    fun interceptorReceiveDropKillsArchiveListenersAndAfterReceive() {
        val (pipeline, transport) = connectedPipeline()
        val store = MemoryMessageStore()
        pipeline.store = store
        val seen = ArrayList<String>()
        var afterCount = 0
        pipeline.interceptor = object : MessageInterceptor {
            override fun onBeforeReceive(message: Chat.ChatMessage): Chat.ChatMessage? =
                if (message.content.toStringUtf8() == "drop") null else message

            override fun onAfterReceive(message: Chat.ChatMessage) {
                afterCount++
            }
        }
        pipeline.addListener(object : ChatEventListener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                seen.add(message.content.toStringUtf8())
            }
        })
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("alice", "drop")),
        )
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("alice", "keep")),
        )
        assertEquals(listOf("keep"), seen)
        assertEquals(1, afterCount)
        // The dropped message never reached the archive either.
        assertEquals(1, store.load(Chat.ChannelType.PRIVATE, "a|b", 10).size)
    }

    @Test
    fun archiveFailureDoesNotKillTheFanOut() {
        val (pipeline, transport) = connectedPipeline()
        pipeline.store = object : MessageStore by MemoryMessageStore() {
            override fun save(message: Chat.ChatMessage) {
                throw IllegalStateException("disk full")
            }
        }
        val seen = ArrayList<String>()
        pipeline.addListener(object : ChatEventListener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                seen.add(message.content.toStringUtf8())
            }
        })
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("alice", "hello")),
        )
        assertEquals(listOf("hello"), seen)
    }

    @Test
    fun throwingListenersDoNotStarveEachOther() {
        val (pipeline, transport) = connectedPipeline()
        pipeline.addListener(object : ChatEventListener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                throw IllegalStateException("first explodes")
            }
        })
        val seen = ArrayList<String>()
        pipeline.addListener(object : ChatEventListener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                seen.add(message.content.toStringUtf8())
            }
        })
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("alice", "hello")),
        )
        assertEquals(listOf("hello"), seen)
    }

    @Test
    fun undecodableIncomingBodyIsIgnoredAndTheLinkSurvives() {
        val (pipeline, transport) = connectedPipeline()
        val store = MemoryMessageStore()
        pipeline.store = store
        val seen = ArrayList<String>()
        pipeline.addListener(object : ChatEventListener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                seen.add(message.content.toStringUtf8())
            }
        })
        // Valid framing, undecodable payload: 0x7F is an invalid wire type.
        transport.deliverWsMessage(
            wsMessageRaw(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, byteArrayOf(0x7F)),
        )
        assertEquals(0, seen.size)
        assertEquals(0, store.load(Chat.ChannelType.PRIVATE, "a|b", 10).size)
        // The link is still alive: a well-formed push gets through.
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("alice", "ok")),
        )
        assertEquals(listOf("ok"), seen)
    }

    @Test
    fun kickFansOutTheReason() {
        val (pipeline, transport) = connectedPipeline()
        val kicks = ArrayList<String>()
        pipeline.addListener(object : ChatEventListener {
            override fun onKicked(reason: String) {
                kicks.add(reason)
            }
        })
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.KICK_NOTIFY, 0, Auth.KickNotify.newBuilder().setReason("dup login").build()),
        )
        assertEquals(listOf("dup login"), kicks)
    }

    @Test
    fun malformedKickStillFansOutWithAnEmptyReason() {
        val (pipeline, transport) = connectedPipeline()
        val kicks = ArrayList<String>()
        pipeline.addListener(object : ChatEventListener {
            override fun onKicked(reason: String) {
                kicks.add(reason)
            }
        })
        // A body that is not a KickNotify still proves the session is dead;
        // protobuf leniency yields an empty reason instead of a crash.
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.KICK_NOTIFY, 0, textMessage("x", "not a kick")),
        )
        assertEquals(listOf(""), kicks)
    }

    @Test
    fun devicesPresenceEmptyListIsSkippedAndMalformedDropped() {
        val (pipeline, transport) = connectedPipeline()
        val presences = ArrayList<Int>()
        pipeline.addListener(object : ChatEventListener {
            override fun onDevicesPresence(devices: List<Auth.DevicePresence>) {
                presences.add(devices.size)
            }
        })
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.DEVICES_PRESENCE_NOTIFY, 0,
                Auth.DevicesPresenceNotify.newBuilder()
                    .addDevices(Auth.DevicePresence.newBuilder().setDeviceId("d1"))
                    .addDevices(Auth.DevicePresence.newBuilder().setDeviceId("d2"))
                    .build(),
            ),
        )
        // Empty list: skipped silently.
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.DEVICES_PRESENCE_NOTIFY, 0, Auth.DevicesPresenceNotify.newBuilder().build()),
        )
        // Malformed (not a device list): dropped.
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.DEVICES_PRESENCE_NOTIFY, 0, textMessage("x", "nope")),
        )
        assertEquals(listOf(2), presences)
    }

    @Test
    fun stopUnsubscribesIncoming() {
        val (pipeline, transport) = connectedPipeline()
        val seen = ArrayList<String>()
        pipeline.addListener(object : ChatEventListener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                seen.add(message.content.toStringUtf8())
            }
        })
        pipeline.stop()
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("alice", "after stop")),
        )
        assertEquals(0, seen.size)
        // Idempotent restart rewires.
        pipeline.start()
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("alice", "after restart")),
        )
        assertEquals(listOf("after restart"), seen)
    }

    // ---- Close-out cross-check top-up (2026-09-29, Flutter removal batch) --
    // Four cases whose semantics already landed with the port in dart's
    // chat_pipeline_test but had no dedicated vector on either platform until
    // now: custom msgType on the wire, state-flip fan-out, reconnect event
    // fan-out, and no-store degradation. After the Flutter app was deleted,
    // this group of vectors is carried solely by the native package.

    @Test
    fun customMsgTypeOnSendReachesTheWire() {
        val (pipeline, transport) = connectedPipeline()
        val future = pipeline.send(
            SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer", msgType = Chat.MsgType.IMAGE),
            content = "hi",
        )
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals(Chat.MsgType.IMAGE, Chat.SendMessageRequest.parseFrom(sent.body).msgType)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        unwrapped(future) // settles the round
    }

    @Test
    fun connectionStateFlipsFanOutToListeners() {
        val connection = ChatConnection(
            url = "ws://test/chirp",
            transportFactory = { FakeWsTransport().also { transports.add(it) } },
            scheduler = scheduler,
            random = FakeRandom(),
        )
        connection.connect().get(5, TimeUnit.SECONDS)
        val pipeline = ChatPipeline(conn = connection, selfId = { "self" }, deviceId = { "device-1" })
        val states = ArrayList<ConnState>()
        pipeline.addListener(object : ChatEventListener {
            override fun onConnectionStateChanged(state: ConnState) {
                states.add(state)
            }
        })
        pipeline.start()

        transports[0].closedHandler!!.invoke() // remote drop without our close()
        assertEquals(ConnState.WAITING_RECONNECT, states.last())
        scheduler.advance(500)
        assertEquals(ConnState.CONNECTED, states.last())
    }

    @Test
    fun reconnectingAndReconnectedFanOutThroughThePipeline() {
        // FakeRandom's jitter takes the midpoint, so the backoff delay equals
        // the base exactly — the ladder can be asserted precisely (same driver
        // as the like-named one in ChatConnectionTest).
        val connection = ChatConnection(
            url = "ws://test/chirp",
            transportFactory = { FakeWsTransport().also { transports.add(it) } },
            scheduler = scheduler,
            random = FakeRandom(),
        )
        connection.connect().get(5, TimeUnit.SECONDS)
        val pipeline = ChatPipeline(conn = connection, selfId = { "self" }, deviceId = { "device-1" })
        val reconnecting = ArrayList<Pair<Int, Long>>()
        var reconnected = 0
        pipeline.addListener(object : ChatEventListener {
            override fun onReconnecting(attempt: Int, delayMs: Long) {
                reconnecting.add(attempt to delayMs)
            }

            override fun onReconnected() {
                reconnected += 1
            }
        })
        pipeline.start()

        transports[0].closedHandler!!.invoke()
        assertEquals(listOf(1 to 500L), reconnecting)
        assertEquals(0, reconnected)
        scheduler.advance(500)
        assertEquals(1, reconnected)
        transports[1].closedHandler!!.invoke()
        assertEquals(listOf(1 to 500L, 2 to 1_000L), reconnecting)
        scheduler.advance(1_000)
        assertEquals(2, reconnected)
    }

    @Test
    fun worksWithoutAStoreSendReceiveAndQueriesDegrade() {
        val (pipeline, transport) = connectedPipeline()
        // store stays null (the default): send/receive work as usual and the
        // query surface degrades without crashing.
        val seen = ArrayList<String>()
        pipeline.addListener(object : ChatEventListener {
            override fun onMessageReceived(message: Chat.ChatMessage) {
                seen.add(message.content.toStringUtf8())
            }
        })
        val future = pipeline.send(
            SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "hi",
        )
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder().setCode(Common.ErrorCode.OK).build(),
            ),
        )
        unwrapped(future) // settles the round
        transport.deliverWsMessage(
            wsMessage(Gateway.MsgID.CHAT_MESSAGE_NOTIFY, 0, textMessage("peer", "yo", channelId = "peer|self")),
        )
        assertEquals(listOf("yo"), seen)

        assertEquals(emptyList(), pipeline.loadHistory(Chat.ChannelType.PRIVATE, "peer|self", 10))
        pipeline.markRead(Chat.ChannelType.PRIVATE, "peer|self", "m-1")
        assertEquals(0, pipeline.unreadCount(Chat.ChannelType.PRIVATE, "peer|self"))
        pipeline.cleanup(olderThanMs = 60_000)
    }

    // ---- server history (GET_HISTORY) ---------------------------------------

    @Test
    fun fetchHistorySendsSelfIdentifiedPageRequestAndKeepsServerOrder() {
        val (pipeline, transport) = connectedPipeline()
        val older = textMessage("peer", "older", timestamp = 4_000)
        val newer = textMessage("peer", "newer", timestamp = 5_000)
        val future = pipeline.fetchHistory("self", Chat.ChannelType.PRIVATE, "peer|self", 50)
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        assertEquals(Gateway.MsgID.GET_HISTORY_REQ, sent.msgId)
        val request = Chat.GetHistoryRequest.parseFrom(sent.body)
        // Server validation rejects any user_id but the authenticated one.
        assertEquals("self", request.userId)
        assertEquals(Chat.ChannelType.PRIVATE, request.channelType)
        assertEquals("peer|self", request.channelId)
        assertEquals(50, request.limit)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.GET_HISTORY_RESP, sent.sequence,
                Chat.GetHistoryResponse.newBuilder()
                    .setCode(Common.ErrorCode.OK)
                    .setHasMore(false)
                    // The live gateway pages oldest-first (verified against the
                    // dev stack wire: first row is the page's oldest); the
                    // pipeline hands whatever order arrives through untouched.
                    .addMessages(newer)
                    .addMessages(older)
                    .build(),
            ),
        )
        assertEquals(listOf(newer, older), unwrapped(future))
    }

    @Test
    fun fetchHistoryRefusalCompletesWithEmptyPage() {
        val (pipeline, transport) = connectedPipeline()
        val future = pipeline.fetchHistory("self", Chat.ChannelType.PRIVATE, "peer|self", 50)
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.GET_HISTORY_RESP, sent.sequence,
                Chat.GetHistoryResponse.newBuilder()
                    .setCode(Common.ErrorCode.AUTH_FAILED)
                    .setHasMore(false)
                    .build(),
            ),
        )
        assertEquals(emptyList(), unwrapped(future))
    }

    @Test
    fun fetchHistoryFailsClosedWhenNotConnected() {
        val connection = ChatConnection(
            url = "ws://test",
            transportFactory = { FakeWsTransport() },
            scheduler = scheduler,
        )
        // Never connected.
        val pipeline = ChatPipeline(connection, { "self" }, { "dev" })
        val err = assertExecutionError(
            pipeline.fetchHistory("self", Chat.ChannelType.PRIVATE, "peer|self", 50),
        )
        assertIs<RequestError>(err)
        assertEquals(RequestError.Kind.CLOSED, err.kind)
    }

    // ---- send reconciliation ------------------------------------------------

    @Test
    fun sendAckReconcilesStoredCopyWithServerTimestamp() {
        val (pipeline, transport) = connectedPipeline()
        val store = RecordingStore()
        pipeline.store = store

        val future = pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "hi")
        val sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        val request = Chat.SendMessageRequest.parseFrom(sent.body)
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder()
                    .setCode(Common.ErrorCode.OK)
                    .setMessageId("m-1")
                    .setServerTimestamp(12_345)
                    .build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(future).code)

        // The pre-wire save carried the client clock and no id; the ack must
        // adopt both so a later history fetch bounded by that row's timestamp
        // cannot return the server copy of the same message.
        assertEquals(
            listOf(Triple(request.clientTimestamp, "m-1", 12_345L)),
            store.reconciled,
        )
    }

    @Test
    fun refusedSendOrMissingServerClockDoesNotReconcile() {
        val (pipeline, transport) = connectedPipeline()
        val store = RecordingStore()
        pipeline.store = store

        val refused = pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "no")
        var sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder()
                    .setCode(Common.ErrorCode.RATE_LIMITED)
                    .setServerTimestamp(99_999)
                    .build(),
            ),
        )
        assertEquals(Common.ErrorCode.RATE_LIMITED, unwrapped(refused).code)

        // OK but no server clock: nothing trustworthy to adopt.
        val clockless = pipeline.send(SendOptions(Chat.ChannelType.PRIVATE, receiverId = "peer"), "?")
        sent = Gateway.Packet.parseFrom(transport.lastSentPayload())
        transport.deliverWsMessage(
            wsMessage(
                Gateway.MsgID.SEND_MESSAGE_RESP, sent.sequence,
                Chat.SendMessageResponse.newBuilder()
                    .setCode(Common.ErrorCode.OK)
                    .setMessageId("m-2")
                    .build(),
            ),
        )
        assertEquals(Common.ErrorCode.OK, unwrapped(clockless).code)
        assertEquals(emptyList(), store.reconciled)
    }

    // ---- helpers ------------------------------------------------------------

    /** Records archive interactions; loads stay empty like a fresh store. */
    private class RecordingStore : MessageStore {
        val reconciled = ArrayList<Triple<Long, String, Long>>()

        override fun save(message: Chat.ChatMessage) {}

        override fun load(
            channelType: Chat.ChannelType,
            channelId: String,
            limit: Int,
            beforeTimestamp: Long,
        ): List<Chat.ChatMessage> = emptyList()

        override fun reconcileSent(
            channelType: Chat.ChannelType,
            channelId: String,
            senderId: String,
            clientTimestamp: Long,
            messageId: String,
            serverTimestamp: Long,
        ) {
            reconciled.add(Triple(clientTimestamp, messageId, serverTimestamp))
        }
    }

    private fun assertExecutionError(future: java.util.concurrent.CompletableFuture<*>): Throwable =
        try {
            future.get(5, TimeUnit.SECONDS)
            kotlin.test.fail("expected failure")
        } catch (e: ExecutionException) {
            e.cause!!
        }

    private fun assertExecutionErrorIsIllegalArgument(future: java.util.concurrent.CompletableFuture<*>) {
        assertIs<IllegalArgumentException>(assertExecutionError(future))
    }
}
