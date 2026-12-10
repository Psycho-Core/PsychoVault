// PsychoVault original source. The queue of commands the window sends a page's renderer thread. A mouse can
// produce hundreds of pointer moves a second and each one can cost a repaint, so moves must not pile up behind
// the click that matters: a run of moves collapses to the latest, resize/scroll keep only the latest, and when
// the queue is full it makes room by dropping an old move rather than refusing a click or a key.
#pragma once
#include "../engine/Psycho_base.hpp"
#include <deque>

namespace pv {

inline bool push_coalescing(std::deque<Json> &queue, Json message, size_t capacity = 1024) {
  const std::string tag = message.str("tag");
  if (tag == "resize" || tag == "scroll") {
    for (auto &queued : queue)
      if (queued.str("tag") == tag) {
        queued = std::move(message);
        return true;
      }
  }
  if (tag == "pointermove" && !queue.empty() && queue.back().str("tag") == "pointermove") {
    queue.back() = std::move(message);  // consecutive moves: only the latest position matters
    return true;
  }
  if (queue.size() >= capacity) {
    for (auto it = queue.begin(); it != queue.end(); ++it)
      if (it->str("tag") == "pointermove") {
        queue.erase(it);
        break;
      }
    if (queue.size() >= capacity) return false;
  }
  queue.push_back(std::move(message));
  return true;
}

} // namespace pv
