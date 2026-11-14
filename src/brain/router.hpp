// maxbrain: the fast local model router.  Picks the starting model tier for one utterance with no model call: a pure
// function of the text, the tier of the previous turn and whether this is a follow-up in the same exchange.
#pragma once
#include <optional>
#include <string>
#include <string_view>

namespace max::brain {

enum class Tier { Light = 0, Standard = 1, Deep = 2 };

const char* tier_name(Tier t);                              // "light" | "standard" | "deep"
std::optional<Tier> parse_tier(std::string_view name);      // "light"/"standard"/"deep" (also haiku/sonnet/opus), else nullopt

struct RouteDecision {
  Tier tier = Tier::Light;
  std::string reason;  // one short phrase for the log (never the utterance itself)
  bool quick = false;  // the owner asked for a brief reply ("quick answer", "briefly", "in one sentence"): no escalation, 1-2 sentences
};

/// `prev` is the tier the previous turn ended on; `followup` is true when that turn was recent (same exchange).
RouteDecision route_tier(const std::string& text, Tier prev, bool followup);

}  // namespace max::brain
