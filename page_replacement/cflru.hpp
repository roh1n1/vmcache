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
// Known-dirty prefix (why a batch does not rescan the window)
//   A resident page can turn from clean to dirty but not back, so once a page
//   is seen dirty it stays dirty until it leaves the tier. Right after loading,
//   almost every page is dirty, and the whole 30% window is dirty, which used to
//   be rescanned (150000 page-header reads under the lock) for every batch of
//   64 victims. The policy now remembers the longest run of known-dirty pages
//   at the old end of the list (`prefixEnd`, `prefixCount`), skips it, and only
//   examines entries behind it. Each page is examined once per visit to the
//   front of the list instead of once per batch. A page that was written back
//   but not yet removed still counts as dirty, which only makes the policy
//   slightly more cautious. The victims are the same as without the shortcut.
//
// Structure is that of lru.hpp: one list per tier behind one mutex, so every
// page access still takes the lock (O(1)); only the window scan got cheaper.

#include <deque>
#include <list>
#include <mutex>
#include <unordered_map>

struct CflruPolicy : ReplacementPolicy {
   struct Entry {
      PID pid;
      bool inPrefix;  // known dirty, and inside [order.begin(), prefixEnd)
   };

   u64 window;  // clean-first window, in pages
   std::mutex mutex;
   std::list<Entry> order;  // front = least recently used, back = most recent
   std::list<Entry>::iterator prefixEnd;  // first entry not known dirty (order.end() if all are)
   u64 prefixCount = 0;                   // entries in [begin, prefixEnd), all known dirty
   std::unordered_map<PID, std::list<Entry>::iterator> where;

   CflruPolicy(u64 capacity, u64 windowPct) : window(capacity * windowPct / 100) {
      if (window == 0)
         window = 1;
      prefixEnd = order.end();
   }

   const char* name() const override { return "cflru"; }

   // Call before an entry leaves its place (erase, or move to the back), so the
   // known-dirty prefix stays a prefix. Caller holds mutex.
   void unlink(std::list<Entry>::iterator it) {
      if (it->inPrefix) {
         it->inPrefix = false;
         --prefixCount;
      } else if (it == prefixEnd) {
         ++prefixEnd;  // the first not-known-dirty entry goes away: the boundary moves on
      }
   }

   // Move an existing entry to the most recent end, outside the prefix.
   void toBack(std::list<Entry>::iterator it) {
      unlink(it);
      bool allPrefix = prefixEnd == order.end();
      order.splice(order.end(), order, it);
      if (allPrefix)
         prefixEnd = it;  // it is now the only entry behind the prefix
   }

   void onInsert(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      auto w = where.find(pid);
      if (w != where.end()) {
         toBack(w->second);
         return;
      }
      bool allPrefix = prefixEnd == order.end();
      order.push_back({pid, false});
      auto it = std::prev(order.end());
      where[pid] = it;
      if (allPrefix)
         prefixEnd = it;
   }

   void onRemove(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      auto w = where.find(pid);
      if (w == where.end())
         return;
      unlink(w->second);
      order.erase(w->second);
      where.erase(w);
   }

   bool needsOnAccess() const override { return true; }

   void onAccess(PID pid, bool) override {
      std::lock_guard<std::mutex> g(mutex);
      auto w = where.find(pid);
      if (w == where.end())
         return;  // not in this tier any more
      toBack(w->second);
   }

   bool dirty(PID pid) const { return isDirty && isDirty(pid); }

   // The simulator's rule, repeated for each victim: first clean page among the
   // oldest `window` pages not yet chosen, else the oldest page not yet chosen.
   // Done in ONE pass over the list per call (same victims, same order): picking
   // a clean page removes it, so every dirty page before it still counts toward
   // the window. Walk the list oldest first with D = dirty pages passed and still
   // present (kept in a FIFO, oldest first):
   //   D >= window : the window is all dirty -> victim is the oldest dirty page
   //   next is clean: it is in the window (D < window) -> victim
   //   next is dirty: D++
   //   list ended   : the window is all dirty -> victim is the oldest dirty page
   // The known-dirty prefix is the start of that FIFO without having to walk it:
   // its pages are dirty, so none of them is a clean victim, and walking them
   // would only fill the FIFO. The pass starts behind the prefix.
   // `out` already holds what earlier calls offered, so the sequence is rebuilt
   // from the start and only the part after those is appended.
   void selectVictims(u64 n, vector<PID>& out) override {
      std::lock_guard<std::mutex> g(mutex);
      u64 skip = out.size() < order.size() ? out.size() : 0;
      u64 target = skip + n, picked = 0;
      auto pick = [&](PID pid) {
         if (picked++ >= skip)
            out.push_back(pid);
      };
      auto pq = order.begin();             // oldest not-yet-chosen page of the prefix
      u64 premain = prefixCount;           // how many prefix pages are still not chosen
      std::deque<std::list<Entry>::iterator> q;  // dirty pages seen behind the prefix, oldest first
      auto s = prefixEnd;                  // next page to look at
      bool contiguous = true;              // no clean page seen yet: dirty ones still extend the prefix
      while (picked < target) {
         u64 d = premain + q.size();
         if (d >= window || s == order.end()) {
            if (d == 0)
               break;  // nothing left
            if (premain > 0) {
               pick(pq->pid);
               ++pq;
               --premain;
            } else {
               pick(q.front()->pid);
               q.pop_front();
            }
            continue;
         }
         auto cur = s++;
         if (dirty(cur->pid)) {
            q.push_back(cur);
            if (contiguous) {  // remember it: it stays dirty until it leaves the tier
               cur->inPrefix = true;
               ++prefixCount;
               prefixEnd = s;
            }
         } else {
            contiguous = false;
            pick(cur->pid);
         }
      }
   }

   // Promotion scan: the most recently used pages are the hot ones.
   void scanResident(u64 batch, const function<void(PID)>& fn) override {
      vector<PID> hot;
      {
         std::lock_guard<std::mutex> g(mutex);
         for (auto it = order.rbegin(); it != order.rend() && hot.size() < batch; ++it)
            hot.push_back(it->pid);
      }
      for (PID pid : hot)  // outside the lock: fn must be free to take page locks
         fn(pid);
   }
};
