#pragma once
// CFLRU: Clean-First LRU (Park et al., 2006), write-aware LRU.
//
// Follows CF_LRU in the WATT simulator (itodnerd/WATT-simulate, algos/cf_lru.hpp):
// an LRU list; to evict, look at the "clean-first window", the least recently
// used CFLRU_WINDOW_PCT percent of the pool (default 30, the value the WATT
// paper uses), and evict the least recently used CLEAN page in it. Dirty pages
// in the window are kept, because evicting them costs an SSD write. If the whole
// window is dirty, evict the oldest page.
//
// Adaptation to vmcache-n:
//  * Dirtiness is not tracked here: the policy asks the buffer manager through
//    ReplacementPolicy::isDirty, which reads Page::dirty from the page header.
//    That flag survives demotion between tiers, which a per-tier flag would not.
//  * Eviction is batched and a returned victim stays in the list until the
//    mechanism removes it (onRemove). selectVictims therefore replays the
//    simulator's one-victim-at-a-time rule on the list with the victims already
//    chosen treated as removed, and continues after the ones `out` holds.
//  * Write-awareness only pays off when a page goes to SSD. Demotion DRAM ->
//    remote writes nothing back, so there the rule just reorders eviction.
//
// Structure is that of lru.hpp: one list per tier behind one mutex. The window
// scan runs under that mutex: up to `window` dirty-flag reads per eviction batch.

#include <deque>
#include <list>
#include <mutex>
#include <unordered_map>

struct CflruPolicy : ReplacementPolicy {
   u64 window;  // clean-first window, in pages
   std::mutex mutex;
   std::list<PID> order;  // front = least recently used, back = most recent
   std::unordered_map<PID, std::list<PID>::iterator> where;

   CflruPolicy(u64 capacity, u64 windowPct) : window(capacity * windowPct / 100) {
      if (window == 0)
         window = 1;
   }

   const char* name() const override { return "cflru"; }

   // Make pid the most recent page (inserting it if new). Caller holds mutex.
   void touch(PID pid) {
      auto it = where.find(pid);
      if (it == where.end()) {
         order.push_back(pid);
         where[pid] = std::prev(order.end());
      } else {
         order.splice(order.end(), order, it->second);
      }
   }

   void onInsert(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      touch(pid);
   }

   void onRemove(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      auto it = where.find(pid);
      if (it == where.end())
         return;
      order.erase(it->second);
      where.erase(it);
   }

   bool needsOnAccess() const override { return true; }

   void onAccess(PID pid, bool) override {
      std::lock_guard<std::mutex> g(mutex);
      auto it = where.find(pid);
      if (it == where.end())
         return;  // not in this tier any more
      order.splice(order.end(), order, it->second);
   }

   bool dirty(PID pid) const { return isDirty && isDirty(pid); }

   // The simulator's rule, repeated for each victim: first clean page among the
   // oldest `window` pages not yet chosen, else the oldest page not yet chosen.
   // Done in ONE pass over the list per call (same victims, same order): picking
   // a clean page removes it, so every dirty page before it still counts toward
   // the window. Walk the list oldest first with D = dirty pages passed and still
   // present (kept in the FIFO `dirtyQ`, oldest first):
   //   D >= window : the window is all dirty -> victim is the oldest dirty page
   //   next is clean: it is in the window (D < window) -> victim
   //   next is dirty: D++
   //   list ended   : the window is all dirty -> victim is the oldest dirty page
   // A page after a long dirty prefix (e.g. right after loading, when everything
   // is dirty) thus costs one scan, not one scan per victim.
   // `out` already holds what earlier calls offered, so the sequence is rebuilt
   // from the start and only the part after those is appended.
   void selectVictims(u64 n, vector<PID>& out) override {
      std::lock_guard<std::mutex> g(mutex);
      u64 skip = out.size() < order.size() ? out.size() : 0;
      u64 target = skip + n, picked = 0;
      std::deque<PID> dirtyQ;
      auto it = order.begin();
      auto pick = [&](PID pid) {
         if (picked++ >= skip)
            out.push_back(pid);
      };
      while (picked < target) {
         if (dirtyQ.size() >= window || it == order.end()) {
            if (dirtyQ.empty())
               break;  // nothing left
            pick(dirtyQ.front());
            dirtyQ.pop_front();
            continue;
         }
         PID pid = *it++;
         if (dirty(pid))
            dirtyQ.push_back(pid);
         else
            pick(pid);
      }
   }

   // Promotion scan: the most recently used pages are the hot ones.
   void scanResident(u64 batch, const function<void(PID)>& fn) override {
      vector<PID> hot;
      {
         std::lock_guard<std::mutex> g(mutex);
         for (auto it = order.rbegin(); it != order.rend() && hot.size() < batch; ++it)
            hot.push_back(*it);
      }
      for (PID pid : hot)  // outside the lock: fn must be free to take page locks
         fn(pid);
   }
};
