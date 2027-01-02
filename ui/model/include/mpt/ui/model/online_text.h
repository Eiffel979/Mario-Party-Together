#pragma once

// The player's words for everything online_room.h reports. Every enum value has a text of its own;
// none of them repeats what another PC sent, but for Difference, which is a plain code.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/rules/title_rules.h"
#include "mpt/ui/model/online_room.h"

namespace mpt::ui {

struct OnlineText {
  std::string heading{};
  std::vector<std::string> lines{};
};

OnlineText end_text(const Ended& ended, TitleId title);
std::string row_block_text(RowBlock block);                  // a few words for the list
std::string row_block_help(RowBlock block, TitleId title);   // what to do about it
std::string difference_text(const Difference& difference);   // empty when there is none
std::string invite_problem_text(InviteProblem problem);
OnlineText start_problem_text(const StartView& start);
std::string game_state_text(GameState state);
std::string start_block_text(StartBlock block);
std::string reach_text(Reach reach);
std::string manual_port_problem_text(ManualPortProblem problem);
std::string region_name(Region region);
std::string join_step_text(JoinStep step);

// What a ruleset that the host sent sets, one line each; `title` may be null. Only values come
// from the other PC, and all names from the title's data.
std::vector<std::string> rules_lines(const TitledRuleset& ruleset, const rules::TitleRules* title);

inline constexpr std::size_t kMaxRoomPassword = 32;
// Printable ASCII, as the amendment for P2-60 says.
bool password_characters(std::string_view text);

}  // namespace mpt::ui
