#pragma once

#include <memory>
#include <string>

// The port's own interface, drawn with Dear ImGui over the game's window: the
// in-game menu and the first-run setup screens. Only builds with the renderer
// have it.
namespace portablekit::gpu {
class VulkanRenderer;
}
namespace portablekit::install {
class InstallerUi;
}

namespace portablekit::ui {

// Puts the interface on the renderer's window. False when it cannot start;
// the game then runs without a menu.
bool attach(gpu::VulkanRenderer &renderer);

// Before each game frame is presented: draws what the interface shows over
// the running game (the hint that says how to open the menu, the network
// overlay, and the menu when it is open over the running game).
void draw_over_game();

// A line of its own over the running game, for a program around the port (the
// desktop app shows its compile progress with it). `visible` is asked before
// every game frame; `draw` then builds it inside that frame with ImGui.
void set_status_overlay(bool (*visible)(), void (*draw)());

// After a game frame's window events: whether the player asked for the menu
// (Esc, or L3+R3 on a gamepad).
[[nodiscard]] bool menu_requested();

// A game profile can detach the menu from the game entirely: Esc, L3+R3 and
// the touch button then open nothing (the port provides its own settings).
void set_menu_enabled(bool enabled);
[[nodiscard]] bool menu_enabled();

// With the menu off, a profile can have Esc (or L3+R3) ask "Exit the game?"
// instead (Gallian Chronicles, 2026-12-06). exit_prompt_requested(), after
// menu_requested() in a frame, says once that it was asked for;
// run_exit_prompt() shows it over the last game frame (the caller pauses the
// game around it) and is true when the player chose to exit.
void set_exit_prompt_enabled(bool enabled);
[[nodiscard]] bool exit_prompt_requested();
bool run_exit_prompt();

// Whether the menu, opened now, pauses the game. Settings decide: "Pause the
// game when the menu opens", and during ad hoc play "Pause during
// multiplayer", off by default because a paused game stops answering its
// peers.
[[nodiscard]] bool menu_pauses();

// Runs the menu over the last game frame until the player closes it. The
// caller pauses the game around it. False: the player chose to quit.
bool run_menu();

// Opens the menu over the running game instead: draw_over_game() then draws
// it with every game frame, and the game gets no input until it closes.
void open_menu_over_game();
[[nodiscard]] bool menu_over_game();
// Once, after the player chose to quit in a menu over the running game.
[[nodiscard]] bool take_quit_request();

// The setup screens as an installer front end, or null without a window.
std::unique_ptr<install::InstallerUi> make_setup_screens();

// Shows a problem that keeps the game from starting. With ask_setup, offers
// to run the setup again. Unavailable when there is no window to show it in.
enum class ProblemAnswer { Unavailable, Quit, SetUpAgain };
ProblemAnswer show_problem(const std::string &title, const std::string &message, bool ask_setup);

} // namespace portablekit::ui
