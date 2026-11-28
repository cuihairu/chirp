package chirp.mobile

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build

/**
 * Notification presentation surface (FCM receive side): message pushes land
 * in a dedicated channel, and tapping one jumps to [MainActivity] with the
 * session key carried along (the [PushRouteParser] routing result).
 *
 * No androidx (in line with this shell's "framework-only Views" contract):
 * platform APIs only. The icon uses a built-in platform drawable — this shell
 * has no res/drawable of its own (even the launcher icon uses the system
 * default).
 */
object ChirpNotifications {

    const val CHANNEL_ID = "chirp_messages"

    /** Deep-link extra carrying the session key ("p:a|b" / "g:gid"). */
    const val EXTRA_ROUTE_KEY = "chirp_route_key"

    /** Receipt handle for the notification permission request. */
    const val REQUEST_NOTIFICATIONS = 1

    /** POST_NOTIFICATIONS is a runtime permission from API 33 on; older versions grant it implicitly. */
    fun hasPermission(context: Context): Boolean =
        Build.VERSION.SDK_INT < 33 ||
            context.checkSelfPermission("android.permission.POST_NOTIFICATIONS") ==
                PackageManager.PERMISSION_GRANTED

    fun requestPermission(activity: MainActivity) {
        if (Build.VERSION.SDK_INT >= 33 &&
            activity.checkSelfPermission("android.permission.POST_NOTIFICATIONS")
                != PackageManager.PERMISSION_GRANTED
        ) {
            activity.requestPermissions(
                arrayOf("android.permission.POST_NOTIFICATIONS"),
                REQUEST_NOTIFICATIONS,
            )
        }
    }

    /** Idempotently create the channel; once created its attributes are immutable, so repeat calls are harmless. */
    fun ensureChannel(context: Context) {
        val manager = context.getSystemService(Context.NOTIFICATION_SERVICE)
            as NotificationManager
        if (manager.getNotificationChannel(CHANNEL_ID) != null) return
        val channel = NotificationChannel(
            CHANNEL_ID,
            "消息",
            NotificationManager.IMPORTANCE_DEFAULT,
        )
        channel.description = "会话消息与 @ 提及"
        manager.createNotificationChannel(channel)
    }

    /**
     * Present one notification. The same session key reuses the same
     * notification id (String.hashCode follows the fixed Java specification
     * algorithm, so it is consistent across processes); a new message
     * replaces the old one — stacking per session rather than bombarding per
     * message. Unroutable pushes (routeKey is null) are still presented, but
     * tapping them just returns to the main screen. Returns false = nothing
     * was presented (notification permission not granted).
     */
    fun post(context: Context, title: String, body: String, routeKey: String?): Boolean {
        if (!hasPermission(context)) return false
        val content = PendingIntent.getActivity(
            context,
            0,
            Intent(context, MainActivity::class.java)
                .setAction(Intent.ACTION_VIEW)
                .putExtra(EXTRA_ROUTE_KEY, routeKey),
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        val builder = Notification.Builder(context, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_dialog_info)
            .setContentTitle(title)
            .setContentText(body)
            .setStyle(Notification.BigTextStyle().bigText(body))
            .setAutoCancel(true)
            .setContentIntent(content)
        val manager = context.getSystemService(Context.NOTIFICATION_SERVICE)
            as NotificationManager
        manager.notify((routeKey?.hashCode() ?: 0), builder.build())
        return true
    }
}
