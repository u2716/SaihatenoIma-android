#pragma once
// Data shared with a companion display (the Thor lower screen): story text
// captured from the guest, and actions requested by the companion UI. All
// functions are thread-safe; the guest thread produces lines and consumes
// actions, the host UI thread does the opposite.
#include "winrecomp/process.hpp"
#include <cstdint>
#include <string>
#include <vector>
namespace wr {
struct CompanionLine { std::uint64_t serial{}; std::string text; };   // UTF-8, '\n' between wrapped rows
// Installs the configured --text-hook (pc:buffer) observer.
void install_companion(Process& process);
std::vector<CompanionLine> companion_lines_after(std::uint64_t serial, std::size_t limit = 200);
// Actions: >0 = WM_COMMAND id for the guest's main window; <0 = runtime actions (see CompanionAction).
enum CompanionAction : int { companion_click = -1, companion_right_click = -2, companion_skip_on = -3, companion_skip_off = -4 };
// A click at client (x,y): encoded below -1000000.
inline int companion_click_at(int x,int y){return -1000000-(x*1000+y);}
void companion_post(int action);
bool companion_take(int& action);
// Requests for the companion UI itself (gamepad Select = next tab), counted until taken.
void companion_request_next_tab();
int companion_take_tab_requests();
}
