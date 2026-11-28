package chirp.mobile.push

import android.content.Context
import chirp.mobile.protocol.PushTokenSource
import com.google.firebase.FirebaseApp
import com.google.firebase.messaging.FirebaseMessaging
import java.util.concurrent.CompletableFuture
import java.util.concurrent.TimeUnit

/**
 * The `chirpPush=true` build: fetch the FCM registration token from
 * FirebaseMessaging.
 *
 * Assumption (called out explicitly in this batch): the `google-services.json`
 * in the repo is a placeholder (no real credentials). The placeholder values
 * let FirebaseApp initialize as usual, but the token request to the Firebase
 * backend is bound to fail → `onResult(null)` → DeviceRegistrar registers an
 * empty token via the same degradation path as dart device_api. Dropping in
 * real credentials (overwriting that file at the same path) makes it work
 * with zero code changes. Devices without Play services take the same null
 * degradation.
 */
class PlatformPushTokenSource(@Suppress("UNUSED_PARAMETER") private val context: Context) : PushTokenSource {
    override fun fetchToken(onResult: (String?) -> Unit) {
        val done = CompletableFuture<String?>()
        try {
            // Returns null when no google-services resources were generated;
            // idempotent on later calls (the app instance wins).
            if (FirebaseApp.initializeApp(context) == null) {
                onResult(null)
                return
            }
            FirebaseMessaging.getInstance().token
                .addOnSuccessListener { done.complete(it) }
                .addOnFailureListener { done.complete(null) }
                .addOnCanceledListener { done.complete(null) }
        } catch (t: Throwable) {
            // No Play services → getInstance() throws; degrade like dart.
            done.complete(null)
        }
        // Play services can hang on the token round-trip: bound it so
        // device registration can't stall forever behind it.
        done.orTimeout(10, TimeUnit.SECONDS)
            .whenComplete { token, err -> onResult(if (err == null) token else null) }
    }
}
