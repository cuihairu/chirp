package chirp.mobile

import android.app.Application
import android.content.Context
import androidx.fragment.app.Fragment

/**
 * Application owner of the process-scoped [ChirpSession]. Screens reach it
 * through [chirpSession] — never cache the session across configuration
 * changes via an activity field.
 */
class ChirpApp : Application() {

    val session: ChirpSession = ChirpSession(this)
}

/** Session accessor reachable as bare `chirpSession` from same-package
 *  activities (receiver = Context). Top-level on purpose: a companion- or
 *  class-scoped extension is invisible to unqualified call sites. */
val Context.chirpSession: ChirpSession
    get() = (applicationContext as ChirpApp).session

/** Fragments are not Contexts; same bare-name receiver as activities. */
val Fragment.chirpSession: ChirpSession
    get() = requireContext().chirpSession
