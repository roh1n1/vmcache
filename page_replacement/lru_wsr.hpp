#pragma once
// LRU_WSR: LRU with Write Sequence Reordering (Jung et al., 2008), write-aware LRU.
//
// Follows LRU_WSR in the WATT simulator (itodnerd/WATT-simulate,
// algos/lru_wsr.hpp): an LRU list where every page has a "second chance" flag,
// cleared on every access. To evict, look at the least recently used page:
//   clean, or flag already set -> evict it
//   dirty and flag not set     -> set the flag, move it to the most recent end
//                                 (a second chance) and look at the next one
// So a dirty page is kept for one more trip through the list, which delays its
// SSD write, but is evicted on the next one unless it is accessed meanwhile.
//
// Adaptation to vmcache-n:
//  * Dirtiness comes from ReplacementPolicy::isDirty (Page::dirty in the page
//    header), see cflru.hpp.
//  * Eviction is batched and a returned victim stays in the list until the
//    mechanism removes it (onRemove). selectVictims walks the list from the
//    front, skipping the victims `out` already holds, and applies the rule above
//    (second chances are real moves, like in the simulator). That gives the same
//    victims in the same order as the simulator's one-at-a-time loop.
//  * Right after loading, every page is dirty and unflagged, so the first
//    eviction sends the whole list around once. The simulator does the same.
//  * A page arriving by migration (onMigrateIn defaults to onInsert) is treated
//    as accessed: most recent, flag cleared.
//
// Structure and cost are those of lru.hpp: one list per tier behind one mutex.

#include <list>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

struct LruWsrPolicy : ReplacementPolicy {
   struct Entry {
      PID pid;
      bool second;  // already got its second chance
   };

   std::mutex mutex;
   std::list<Entry> order;  // front = least recently used, back = most recent
   std::unordered_map<PID, std::list<Entry>::iterator> where;

   const char* name() const override { return "lruwsr"; }

   // Make pid the most recent page with its flag cleared. Caller holds mutex.
   void touch(PID pid) {
      auto it = where.find(pid);
      if (it == where.end()) {
         order.push_back({pid, false});
         where[pid] = std::prev(order.end());
      } else {
         order.splice(order.end(), order, it->second);
         it->second->second = false;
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
      if (where.count(pid))
         touch(pid);  // not in this tier any more otherwise
   }

   bool dirty(PID pid) const { return isDirty && isDirty(pid); }

   // `out` already holds what earlier calls of this eviction offered (they are
   // still in the list), so skip those; start over if everything was offered.
   void selectVictims(u64 n, vector<PID>& out) override {
      std::lock_guard<std::mutex> g(mutex);
      std::unordered_set<PID> offered(out.begin(), out.end());
      if (offered.size() >= order.size())
         offered.clear();
      u64 found = 0;
      // Each page is passed at most twice: once to get its second chance, once
      // more as a victim. The bound only guards against a changing list.
      u64 budget = 2 * order.size() + 2;
      auto it = order.begin();
      for (; found < n && budget > 0; --budget) {
         if (it == order.end()) {
            // Reached the end: pages that just got a second chance are behind us
            // now, so go round again (skipping what is already offered).
            if (offered.size() >= order.size())
               break;
            it = order.begin();
         }
         auto cur = it++;
         if (offered.count(cur->pid))
            continue;
         if (cur->second || !dirty(cur->pid)) {
            out.push_back(cur->pid);
            offered.insert(cur->pid);
            ++found;
         } else {  // dirty, first time at the front: second chance
            cur->second = true;
            order.splice(order.end(), order, cur);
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
