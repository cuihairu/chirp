#pragma once

#include <string>

namespace chirp {
namespace sdk {

// Command handler: the game registers chat commands (e.g. /trade, /invite,
// /help). When a player types "/xxx args" in the chat box, the SDK walks the
// registered CommandHandlers, finds the matching command and executes it.
class CommandHandler {
 public:
  virtual ~CommandHandler() = default;

  // Command name (without the slash), e.g. "trade", "invite", "help".
  virtual std::string GetName() const = 0;

  // Command description for display in /help.
  virtual std::string GetDescription() const = 0;

  // Usage example, e.g. "/trade <player name>".
  virtual std::string GetUsage() const { return "/" + GetName(); }

  // Execute the command. args is the raw string after the command name
  // (whitespace preserved). sender_id is the ID of the player running the
  // command. Returns true if handled, false if unrecognized (pass to the next
  // handler).
  virtual bool Execute(const std::string& args,
                       const std::string& sender_id) = 0;
};

}  // namespace sdk
}  // namespace chirp
