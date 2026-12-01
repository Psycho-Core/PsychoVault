// PsychoVault original source. P4: the browser's direct request path on my own stack: my DNS policy, sockets,
// TLS, HTTP client, redirects and content decoding, under the same NetworkPolicy the WinHTTP path obeys (blocking
// rules, https upgrades, cookies, referrer, Do-Not-Track, Strict-Transport-Security). It is off unless asked
// for (the --own-net switch), so the browser keeps using WinHTTP until this path has earned its place.
#pragma once
#include "Psycho_network.hpp"

namespace pv {

// Turns the own-stack direct path on or off for the whole process.
void set_own_stack_enabled(bool enabled);
bool own_stack_enabled();
// How many requests my own stack has carried since the process started (diagnostics and smoke reports).
uint64_t own_stack_requests();

// One request, redirects included. `initial` has already passed prepare_request in the caller (policy block and
// the first https upgrade); every later hop is checked here.
Resource own_fetch(const Url &initial, const NetworkPolicy &policy, const RequestOptions &options, int timeout_ms,
                   size_t max_bytes);

} // namespace pv
