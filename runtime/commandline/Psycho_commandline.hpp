// PsychoVault original source. Validated argv for the browser entry point.
// P1/S041 of docs/Psycho_MASTER-PLAN.md.
#pragma once
#include "../ipc/Psycho_bus.hpp"
#include <string>
#include <vector>

namespace pv::rt {

struct CommandLineOptions {
  std::vector<std::string> urls;
  std::string profile_directory;
  std::string language;
  std::string capture_path; // retained for the shell's conformance harness
  std::string smoke_bridge_url; // test-only address submitted through the app UI
  bool private_mode = false;
  bool diagnostics = false;
  bool smoke = false;
  bool smoke_tabs = false; // test-only: exercise the tab and history models, no network
  bool smoke_services = false; // test-only: exercise broker services and crash recovery
  bool own_net = false;   // send direct requests through my own network stack instead of WinHTTP
  bool no_chrome = false; // draw the page alone, without the engine-rendered browser frame
  bool chrome = false; // S081: draw the browser frame as an engine-rendered page
  bool smoke_settings = false; // test-only: press a settings switch and check the profile changed
  bool smoke_chrome = false; // test-only: drive the frame's own buttons through real input
  bool expect_image = false;
};

// Parses argv without constructing a shell command or starting a process.
// URLs are HTTP(S), about:blank, or registered psychovault:// pages only.
// Repeated --url and positional URLs preserve input order.
bool parse_command_line(const std::vector<std::string> &arguments,
                        CommandLineOptions &options, Error &error);
std::vector<std::string> command_line_startup_urls(const CommandLineOptions &options);

bool valid_language_tag(const std::string &language);

} // namespace pv::rt
