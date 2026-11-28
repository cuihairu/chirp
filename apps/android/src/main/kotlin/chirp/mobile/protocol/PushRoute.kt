package chirp.mobile.protocol

/**
 * FCM receive face (P5, same semantics as iOS `PushRouteParser`): data →
 * navigable route + foreground-presentation verdict.
 *
 * Server contract (read back from `notification_service.cc`): custom data is
 * flattened into the FCM `data` object (on the Firebase side the flat map
 * `remoteMessage.data`, unlike APNs' nested `chirp_data` key);
 * `click_action` deep links appear only on the PushNotificationRequest proto
 * request face, **never in the push payload** — deep links can only be
 * reverse-resolved from data. All server emitters
 * (NotifyNewMessage/NotifyMention/call/badge_update) omit `channel_type`.
 * Pure Kotlin with zero android dependencies: the shell and
 * FirebaseMessagingService only switch threads and render, while all verdict
 * logic lives here so the JVM gate can cover it.
 */
object PushRouteParser {

    /**
     * Routeable push categories: only session messages deserve a deep link.
     * `call` (voice incoming call), `badge_update` (badge sync,
     * notification_service.cc) and unknown types are never routed — tapping
     * them lands nowhere anyway.
     */
    enum class Kind { MESSAGE, MENTION }

    /** One routeable push: a category plus a session key ("p:a|b" / "g:gid",
     *  isomorphic with ChatPipeline's sorted-pair DM key and the web
     *  conversation key). */
    data class Route(val kind: Kind, val channelKey: String)

    /**
     * Parse FCM data. Every unrouteable case (call/badge_update/unknown
     * type/no channel/team·world channel/malformed key) returns null — the
     * caller treats that as "present as usual, do not navigate"; better to
     * skip the jump than to guess.
     */
    fun route(data: Map<String, String>): Route? {
        val type = data["type"] ?: return null
        val kind = when (type) {
            "message" -> Kind.MESSAGE
            "mention" -> Kind.MENTION
            else -> return null // call / badge_update / silent misc / unknown
        }

        val channelId = data["channel_id"]
        if (channelId.isNullOrEmpty()) return null

        val key = when (data["channel_type"] ?: "") {
            "guild" -> "g:$channelId"
            "private" -> "p:$channelId"
            "team", "world" ->
                // Game-plane channels have no corresponding session row in the
                // companion, so don't guess a route.
                return null
            "" ->
                // The notification service's own emitters omit channel_type:
                // a DM key always contains '|' while a group id shaped like
                // group_<ms>_<n> never does — only treat '|' as a DM, and
                // stay conservative (no routing) when unsure.
                if (!channelId.contains("|")) return null else "p:$channelId"
            else -> return null // future channel types: keep un-routed until a session surface exists
        }

        // Key-shape structural gate (same as the iOS SessionChannel structural
        // gate): a sorted DM pair must be exactly two segments, both non-empty —
        // malformed pairs like "a|b|c" and empty segments like "a|"/"|b" are
        // rejected; a bad key pushed onto the nav stack would only open an
        // empty chat screen, so better not to jump.
        if (key.startsWith("p:")) {
            val pair = key.removePrefix("p:").split('|')
            if (pair.size != 2 || pair[0].isEmpty() || pair[1].isEmpty()) return null
        }
        return Route(kind, key)
    }
}

/**
 * Foreground-presentation verdict (same semantics as iOS
 * `PushForegroundPolicy` / web ChatPage): suppress the banner **only while
 * that session is being viewed**; everything else is presented as usual —
 * outside any session, viewing a different session, or unrouteable (null) all
 * present, better too many than a miss. On Android "being viewed" means the
 * Activity is in the foreground with that session open (the shell maintains
 * the current session key in onResume/onPause); background arrivals are
 * presented by the system as usual and do not go through here.
 */
object PushForegroundPolicy {

    fun shouldPresent(activeChannelKey: String?, routeChannelKey: String?): Boolean {
        val active = activeChannelKey ?: return true
        val route = routeChannelKey ?: return true
        return active != route
    }
}
