#pragma once

#include <functional>
#include <string>

namespace chirp {
namespace sdk {

// Auth provider: the game implements this interface to connect its own login
// system to the SDK. The SDK calls GetToken() when it needs authentication and
// OnTokenExpired() when the token has expired.
class AuthProvider {
 public:
  virtual ~AuthProvider() = default;

  // Provide the auth token (a JWT or custom token issued by the game login
  // system). The SDK calls this on the first Login after Connect.
  virtual std::string GetToken() = 0;

  // Token-expired callback. Fires when the SDK detects AUTH_FAILED from the
  // server. The renew callback: after refreshing the token the game calls
  // renew(new_token) and the SDK retries login automatically. If the game
  // cannot refresh (e.g. the login session is no longer valid), it does not
  // call renew and the SDK enters the Disconnected state.
  virtual void OnTokenExpired(
      std::function<void(const std::string&)> renew) = 0;

  // Auth result callback.
  virtual void OnAuthResult(int /*code*/, const std::string& /*user_id*/) {}
};

}  // namespace sdk
}  // namespace chirp
