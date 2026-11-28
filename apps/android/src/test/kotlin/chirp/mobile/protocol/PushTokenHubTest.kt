package chirp.mobile.protocol

import kotlin.test.Test
import kotlin.test.assertEquals

/**
 * PushTokenHub: semantic pins for FCM refresh → process-wide latest + listener
 * fan-out. Singleton state is shared across cases (same JVM), so each case
 * uses its own token and removes its listener in finally.
 */
class PushTokenHubTest {

    @Test
    fun rememberUpdatesLatestAndFansOut() {
        val seen = mutableListOf<String>()
        val listener = PushTokenHub.Listener { seen.add(it) }
        PushTokenHub.addListener(listener)
        try {
            // The singleton latest may already be occupied by another case
            // (same JVM), so don't assert the initial value across cases.
            PushTokenHub.remember("tok-round")
            assertEquals("tok-round", PushTokenHub.latest())
            assertEquals(listOf("tok-round"), seen)
        } finally {
            PushTokenHub.removeListener(listener)
        }
    }

    @Test
    fun blankTokenIsIgnored() {
        val seen = mutableListOf<String>()
        val listener = PushTokenHub.Listener { seen.add(it) }
        PushTokenHub.addListener(listener)
        try {
            val before = PushTokenHub.latest()
            PushTokenHub.remember("")
            PushTokenHub.remember("   ")
            assertEquals(before, PushTokenHub.latest(), "空 token 不动 latest")
            assertEquals(emptyList(), seen, "空 token 不扇出")
        } finally {
            PushTokenHub.removeListener(listener)
        }
    }

    @Test
    fun unchangedTokenDoesNotRefire() {
        val seen = mutableListOf<String>()
        val listener = PushTokenHub.Listener { seen.add(it) }
        PushTokenHub.addListener(listener)
        try {
            PushTokenHub.remember("tok-dedupe")
            PushTokenHub.remember("tok-dedupe")
            assertEquals(listOf("tok-dedupe"), seen, "同 token 幂等，只扇出一次")
        } finally {
            PushTokenHub.removeListener(listener)
        }
    }

    @Test
    fun removeListenerStopsFanOut() {
        val seen = mutableListOf<String>()
        val listener = PushTokenHub.Listener { seen.add(it) }
        PushTokenHub.addListener(listener)
        PushTokenHub.removeListener(listener)
        PushTokenHub.remember("tok-after-remove")
        assertEquals(emptyList(), seen)
    }

    @Test
    fun throwingListenerDoesNotBlockSiblings() {
        val seen = mutableListOf<String>()
        val bad = PushTokenHub.Listener { throw IllegalStateException("boom") }
        val good = PushTokenHub.Listener { seen.add(it) }
        PushTokenHub.addListener(bad)
        PushTokenHub.addListener(good)
        try {
            PushTokenHub.remember("tok-iso")
            assertEquals(listOf("tok-iso"), seen, "抛异常的监听者不拖累其余")
        } finally {
            PushTokenHub.removeListener(bad)
            PushTokenHub.removeListener(good)
        }
    }

    @Test
    fun listenerMayReenterRememberWithoutDeadlock() {
        var calls = 0
        val listener = PushTokenHub.Listener { token ->
            calls++
            if (calls == 1) PushTokenHub.remember(token) // re-entry with the same token: idempotent no-op
        }
        PushTokenHub.addListener(listener)
        try {
            PushTokenHub.remember("tok-re") // fan-out happens outside the lock, so this returns synchronously
            assertEquals(1, calls)
        } finally {
            PushTokenHub.removeListener(listener)
        }
    }
}
