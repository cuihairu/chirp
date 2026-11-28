package chirp.mobile.push

import android.util.Log
import chirp.mobile.ActiveChannel
import chirp.mobile.ChirpNotifications
import chirp.mobile.protocol.PushForegroundPolicy
import chirp.mobile.protocol.PushRouteParser
import chirp.mobile.protocol.PushTokenHub
import com.google.firebase.messaging.FirebaseMessagingService
import com.google.firebase.messaging.RemoteMessage

/**
 * FCM receive face (P5, same verdict as the iOS AppDelegate): data is
 * reverse-resolved into a route by [PushRouteParser], and "currently viewing
 * that session" suppresses the banner via [PushForegroundPolicy] (online
 * notifications are already rendered inside the shell by CHAT_MESSAGE_NOTIFY,
 * so a duplicate popup is just noise); everything else is presented as usual
 * with a clickable deep link.
 *
 * This class is compiled only in `-PchirpPush=true` builds
 * (firebase-messaging is on the classpath only in that build); the manifest
 * service entry exists unconditionally, but is inert in the default build.
 *
 * Token face (registration side, M3.5 landed plus the refresh arm):
 * onNewToken records the refreshed token in [PushTokenHub] (process-wide
 * latest + listener fan-out) — the logged-in shell listener then immediately
 * re-registers on the existing connection (the server's RegisterDevice does
 * create-or-update by device_id, so overwriting the same key swaps the
 * token); while logged out it only records the latest, and the next login
 * registers the latest token anyway.
 */
class ChirpFirebaseService : FirebaseMessagingService() {

    override fun onMessageReceived(remoteMessage: RemoteMessage) {
        val route = PushRouteParser.route(remoteMessage.data)
        if (route != null &&
            !PushForegroundPolicy.shouldPresent(ActiveChannel.key, route.channelKey)
        ) {
            return // that session is being viewed: suppress the banner, the shell log is already rendering this message
        }
        val notification = remoteMessage.notification
        ChirpNotifications.post(
            context = this,
            title = notification?.title
                ?: remoteMessage.data["from_user_id"]
                ?: "chirp",
            body = notification?.body ?: "",
            routeKey = route?.channelKey,
        )
    }

    override fun onNewToken(token: String) {
        // Refresh arm: record the latest token + fan out to listeners (the
        // logged-in shell re-registers immediately).
        PushTokenHub.remember(token)
        Log.i(TAG, "fcm token refreshed; fan-out dispatched")
    }

    private companion object {
        const val TAG = "ChirpPush"
    }
}
