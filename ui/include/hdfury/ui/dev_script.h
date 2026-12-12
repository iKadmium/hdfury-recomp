// SPDX-License-Identifier: GPL-3.0-or-later
/* Developer aids: scripted input for tests with no one at the screen. */
#pragma once
#include <string>
#include <vector>

namespace hdfury::ui {
/* The steps of a comma-separated script in environment variable `env`
 * (HDFURY_MENUS_SCRIPT, HDFURY_GAME_SCRIPT), and one step pushed as a real
 * input event: up, down, left, right, enter, esc; pad-up, pad-down,
 * pad-left, pad-right, pad-a, pad-b, pad-lb, pad-rb,
 * pad-select, pad-start. */
std::vector<std::string> menu_script_steps(const char* env);
void push_script_input(const std::string& step);
}  // namespace hdfury::ui
