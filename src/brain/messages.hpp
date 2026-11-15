// maxbrain: spoken-friendly strings (identical to the constants in brain.py) and error classification.
#pragma once
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace max::brain {

inline constexpr const char* kMsgNotLoggedIn =
    "I can't reach Claude because I'm not signed in. Open a terminal, run claude login, then try me again.";
inline constexpr const char* kMsgRateLimit = "I've hit my usage limit for now. Give it a little while and try again.";
inline constexpr const char* kMsgBilling = "There's a billing problem with the Claude account, so I can't think right now.";
inline constexpr const char* kMsgServer = "Claude seems to be having trouble right now. Try again in a moment.";
inline constexpr const char* kMsgTimeout = "That's taking too long, so I stopped. Want me to try again?";
inline constexpr const char* kMsgNoCli = "I can't find the Claude Code program that I rely on, so I can't think right now.";
inline constexpr const char* kMsgMaxTurns = "I went back and forth on that for a while and had to stop. Want me to try again?";
inline constexpr const char* kMsgApiKey =
    "Claude is set up to bill an API key instead of your subscription, so I've stopped. "
    "Remove the API key from the environment and restart me.";
inline constexpr const char* kMsgGeneric = "Sorry, something went wrong on my end. Check the log if it keeps happening.";
inline constexpr const char* kMsgReconnectFailed = "I lost my connection to Claude and couldn't get it back. Try again in a moment.";
inline constexpr const char* kMsgGateError = "The safety check failed for this one action, so it was not run. Nothing else is blocked: other actions and a corrected retry are fine.";
inline constexpr const char* kMsgGateDenied = "This one action was not carried out by the safety system. Nothing else is blocked: other actions and a corrected retry are fine.";

/// An error whose `spoken` text is safe and friendly to say out loud.
struct BrainError : std::runtime_error {
  BrainError(std::string spoken_text, const std::string& detail = {})
      : std::runtime_error(detail.empty() ? spoken_text : detail), spoken(std::move(spoken_text)) {}
  std::string spoken;
};
/// The CLI process died or the stream broke: a retry (reconnect + resume) may help.
struct ConnectionLost : std::runtime_error {
  using std::runtime_error::runtime_error;
};
/// claude.exe could not be found or started.
struct CliNotFound : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/// Map an error label / HTTP status / error text to a spoken sentence (spoken_for_kind in brain.py).
std::string spoken_for_kind(const std::string& kind, std::optional<int> status, const std::string& text);

}  // namespace max::brain
