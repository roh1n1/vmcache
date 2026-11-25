#pragma once
// LRU-2 (LRU-K with K=2): evict the page whose SECOND most recent access is
// oldest. A page seen only once has no second access (backward K-distance of
// infinity), so it is evicted before any page seen twice; ties among those are
// broken by the oldest last access. This is what makes LRU-2 scan resistant
// where plain LRU is not.
//
// Corresponds to LRU_K_Z(2,-1) in the WATT simulator (itodnerd/WATT-simulate,
// algos/lru_k.hpp + EvictStrategy.hpp), which is the paper's LRU2. Z is the size
// of the out-of-memory history: Z=0 keeps none, Z=-1 keeps it forever and
// restores it when the page is accessed again. The history lives in the shared
// PageHistory (history.hpp), so it survives eviction and tier migration; this
// class only keeps the ordering of the pages resident in ITS tier.
//
// Structure: an ordered set keyed by (t2, t1, pid) so the front is always the
// best victim, with t1/t2 read from PageHistory. One mutex per tier, the same
// non-scalable shared structure as lru.hpp.
//   t1 = time of the most recent access, t2 = time of the one before (0 = none)
//
// What counts as an access: a fault-in or new page (onInsert) and every fix of
// a resident page (onAccess). Demotion and promotion (onMigrateIn) are NOT
// accesses and leave the history untouched.
//
// Stale keys: an unlocked (optimistic) read can log an access while its page is
// being demoted/promoted, so a set entry may carry old times. selectVictims
// re-keys such entries before offering them and onRemove finds them by pid, so
// neither a wrong order nor a ghost entry lasts.
//
// A returned victim stays in the set until the mechanism really evicts or
// demotes it (onRemove); a skipped candidate stays near the front and may be
// offered again.

#include <mutex>
#include <set>
#include <tuple>

struct Lru2Policy : ReplacementPolicy {
   typedef std::tuple<u64, u64, PID> Key;  // (t2, t1, pid)

   PageHistory* history;
   std::mutex mutex;
   std::set<Key> byKDistance;  // begin() = best victim

   explicit Lru2Policy(PageHistory* h) : history(h) {}

   const char* name() const override { return "lru2"; }

   // Record an access. Re-keys the page if it is in this tier's set; with
   // insert=true it is added to the set regardless. Caller holds mutex.
   void touch(PID pid, bool insert) {
      u64 t1, t2;
      history->get(pid, t1, t2);
      bool resident = byKDistance.erase(Key(t2, t1, pid)) > 0;
      history->record(pid, t1, t2);
      if (resident || insert)
         byKDistance.insert(Key(t2, t1, pid));
   }

   // Fault-in or new page: this is an access, and any history is restored.
   void onInsert(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      touch(pid, true);
   }

   // Demotion/promotion into this tier: resident here, but not accessed.
   void onMigrateIn(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      u64 t1, t2;
      history->get(pid, t1, t2);
      if (t1 == 0)
         touch(pid, true);  // never recorded (should not happen): treat as access
      else
         byKDistance.insert(Key(t2, t1, pid));
   }

   // Leaves this tier; its history stays in the shared store.
   void onRemove(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      u64 t1, t2;
      history->get(pid, t1, t2);
      if (byKDistance.erase(Key(t2, t1, pid)) > 0)
         return;
      // Key was stale (an unlocked read logged an access while the page moved
      // tiers, see the header). Rare: find the entry by pid so no ghost stays.
      for (auto it = byKDistance.begin(); it != byKDistance.end(); ++it) {
         if (std::get<2>(*it) == pid) {
            byKDistance.erase(it);
            break;
         }
      }
   }

   bool needsOnAccess() const override { return true; }

   void onAccess(PID pid, bool) override {
      std::lock_guard<std::mutex> g(mutex);
      touch(pid, false);  // history is updated even if the page just left this tier
   }

   // Best victims first. `out` already holds what earlier calls of this
   // eviction offered, so continue after those; wrap around if we ran out.
   void selectVictims(u64 n, vector<PID>& out) override {
      std::lock_guard<std::mutex> g(mutex);
      u64 skip = out.size() < byKDistance.size() ? out.size() : 0;
      auto it = byKDistance.begin();
      std::advance(it, skip);
      vector<Key> stale;
      for (u64 i = 0; i < n && it != byKDistance.end(); ++i, ++it) {
         PID pid = std::get<2>(*it);
         u64 t1, t2;
         history->get(pid, t1, t2);
         if (std::get<0>(*it) == t2 && std::get<1>(*it) == t1)
            out.push_back(pid);
         else
            stale.push_back(*it);  // key out of date, see the header
      }
      // Re-key stale entries under their real history; offered on a later call.
      for (const Key& k : stale) {
         PID pid = std::get<2>(k);
         u64 t1, t2;
         history->get(pid, t1, t2);
         byKDistance.erase(k);
         byKDistance.insert(Key(t2, t1, pid));
      }
   }

   // Promotion scan: pages with the most recent K-th access are the hot ones.
   void scanResident(u64 batch, const function<void(PID)>& fn) override {
      vector<PID> hot;
      {
         std::lock_guard<std::mutex> g(mutex);
         for (auto it = byKDistance.rbegin(); it != byKDistance.rend() && hot.size() < batch; ++it)
            hot.push_back(std::get<2>(*it));
      }
      for (PID pid : hot)  // outside the lock: fn must be free to take page locks
         fn(pid);
   }
};
