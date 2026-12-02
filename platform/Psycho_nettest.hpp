// PsychoVault original source. P4: the real stages behind psychovault://nettest. Each probe measures one thing with
// the same code a page load uses (my DNS policy, sockets, TLS, HTTP stack, or the configured proxy), says exactly what
// it measured, and says what it could not see. A probe that cannot run says so; it is never reported as a pass.
#pragma once
#include "Psycho_network.hpp"
#include <string>

namespace pv {

struct NettestTarget {
  std::string scheme = "https", host = "example.com", path = "/";
  int port = 443;
  int timeout_ms = 15000;
};

struct ProbeOutcome {
  bool ok = false;
  std::string detail;
  std::string unavailable;  // non-empty when the probe could not run at all (for example no TLS provider in this build)
};

ProbeOutcome nettest_dns(const NetworkPolicy &policy, const NettestTarget &target);
ProbeOutcome nettest_tcp(const NetworkPolicy &policy, const NettestTarget &target);
ProbeOutcome nettest_tls(const NetworkPolicy &policy, const NettestTarget &target);
ProbeOutcome nettest_http(const NetworkPolicy &policy, const NettestTarget &target);
ProbeOutcome nettest_proxy(const NetworkPolicy &policy, const NettestTarget &target);
ProbeOutcome nettest_dns_leak(const NetworkPolicy &policy, const NettestTarget &target);

} // namespace pv
