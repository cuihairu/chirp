package chirp.mobile

/**
 * The session key currently being viewed ("p:a|b" / "g:gid"): it has a value
 * only while the shell is in the foreground with that session open
 * (computed in onResume, cleared in onPause). The FCM receive service reads
 * it to make the foreground-presentation verdict (same semantics as
 * [PushForegroundPolicy]: suppress the banner only while that session is
 * actually on screen).
 *
 * The static singleton outlives any Activity/Service — a push service has no
 * Activity context through which to ask "what is being viewed right now",
 * so a single process-wide @Volatile slot is the minimal wiring surface.
 */
object ActiveChannel {
    @Volatile
    var key: String? = null
}
