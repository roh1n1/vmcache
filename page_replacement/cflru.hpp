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
// Structure and cost are those of lru.hpp: one list per tier behind one mutex.
// The window scan runs under that mutex but stops at the first clean page.

#include <list>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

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
   void selectVictims(u64 n, vector<PID>& out) override {
      std::lock_guard<std::mutex> g(mutex);
      u64 skip = out.size() < order.size() ? out.size() : 0;
      std::unordered_set<PID> taken;
      for (u64 k = 0; k < skip + n && taken.size() < order.size(); ++k) {
         PID oldest = 0, clean = 0;
         bool haveOldest = false, haveClean = false;
         u64 seen = 0;
         for (auto it = order.begin(); it != order.end() && seen < window; ++it) {
            if (taken.count(*it))
               continue;
            if (!haveOldest) {
               oldest = *it;
               haveOldest = true;
            }
            if (!dirty(*it)) {
               clean = *it;
               haveClean = true;
               break;
            }
            ++seen;
         }
         if (!haveOldest)
            break;
         PID pick = haveClean ? clean : oldest;
         taken.insert(pick);
         if (k >= skip)
            out.push_back(pick);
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
