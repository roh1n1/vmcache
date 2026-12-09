#pragma once
// ARC (Adaptive Replacement Cache, Megiddo & Modha 2003).
//
// Follows ARC.hpp in the WATT simulator (itodnerd/WATT-simulate): four lists,
//   T1  resident pages seen once          (recent)
//   T2  resident pages seen at least twice (frequent)
//   B1  ghosts: PIDs recently evicted from T1 (no data, history only)
//   B2  ghosts: PIDs recently evicted from T2
// and a target size p for T1 that adapts: a hit in B1 means T1 was too small
// (p grows by max(1, |B2|/|B1|)), a hit in B2 means T2 was too small (p shrinks
// by max(1, |B1|/|B2|)). Victims come from T1 if |T1| > p, else from T2. The
// ghost lists are bounded: |T1|+|B1| <= c and total <= 2c (c = tier capacity).
// All lists are LRU-ordered: front = least recent, back = most recent.
//
// Adaptation to vmcache-n (differences from the simulator):
//  * The simulator adapts p inside evictOne, i.e. only while the cache is full.
//    Here p adapts at the ghost hit itself (onInsert), as in the original paper;
//    the two agree once the cache is full.
//  * The simulator evicts one page per miss and knows the incoming page. Here
//    eviction is batched and does not know it, so the ghost hit is handled at
//    onInsert and selectVictims only applies the |T1| vs p rule. The "tie goes
//    to T1" case (a B2 hit with |T1| == p) is remembered in tieToT1 and used by
//    the next selectVictims.
//  * A page moves to a ghost list when it leaves THIS tier by any route, also a
//    demotion: for the DRAM tier "was evicted and wanted again" is the signal
//    ARC needs, even if the page still lives in remote memory. Each tier has its
//    own ARC and ghost lists (a ghost made in the remote tier is not seen by DRAM).
//  * A page arriving by migration (onMigrateIn) is not an access: it is placed in
//    T2 if this tier has a ghost for it, else T1, and p is not adapted.
// An access to a resident page (onAccess) moves it to the back of T2.
//
// One mutex per tier; same non-scalable shared structure as lru.hpp.
//
// A returned victim stays in T1/T2 until the mechanism really evicts or demotes
// it (onRemove); a skipped candidate may be offered again.

#include <list>
#include <mutex>
#include <unordered_map>

struct ArcPolicy : ReplacementPolicy {
   enum Which : u8 { T1, T2, B1, B2 };
   struct Loc {
      Which which;
      std::list<PID>::iterator it;
   };

   u64 c;      // capacity of this tier in pages
   u64 p = 0;  // target size of T1
   bool tieToT1 = false;
   std::mutex mutex;
   std::list<PID> lists[4];
   std::unordered_map<PID, Loc> where;

   // Reserve the hash table for its maximum size (T1+T2+B1+B2 <= 2c) once, so it never rehashes:
   // a rehash asks for a new large array, which needs a new memory mapping, and the process sits at
   // the vm.max_map_count limit during runs (std::bad_alloc). Does not change any decision.
   explicit ArcPolicy(u64 capacity) : c(capacity) { where.reserve(2 * capacity + 1024); }

   const char* name() const override { return "arc"; }

   u64 size(Which w) const { return lists[w].size(); }

   // Put pid at the back (most recent end) of list w. Caller holds mutex.
   void pushBack(PID pid, Which w) {
      lists[w].push_back(pid);
      where[pid] = {w, std::prev(lists[w].end())};
   }

   // Remove pid from whichever list holds it. Caller holds mutex.
   void erase(std::unordered_map<PID, Loc>::iterator it) {
      lists[it->second.which].erase(it->second.it);
      where.erase(it);
   }

   // Keep the ghost lists bounded (ARC invariants). Caller holds mutex.
   void trimGhosts() {
      while (size(T1) + size(B1) > c && !lists[B1].empty()) {
         where.erase(lists[B1].front());
         lists[B1].pop_front();
      }
      while (size(T1) + size(T2) + size(B1) + size(B2) > 2 * c && !lists[B2].empty()) {
         where.erase(lists[B2].front());
         lists[B2].pop_front();
      }
   }

   // Move a resident page to the back of T2. Caller holds mutex.
   void promoteToT2(std::unordered_map<PID, Loc>::iterator it) {
      Loc& l = it->second;
      lists[T2].splice(lists[T2].end(), lists[l.which], l.it);
      l.which = T2;
   }

   // Fault-in or new page: an access. Adapts p on a ghost hit.
   void onInsert(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      auto it = where.find(pid);
      if (it != where.end()) {
         Which w = it->second.which;
         if (w == T1 || w == T2) {  // already resident: count it as a hit
            promoteToT2(it);
            return;
         }
         u64 b1 = size(B1), b2 = size(B2);
         if (w == B1) {  // T1 was too small: grow p
            u64 delta = b1 >= b2 ? 1 : b2 / b1;
            p = std::min(p + delta, c);
            tieToT1 = false;
         } else {  // B2: T2 was too small: shrink p
            u64 delta = b2 >= b1 ? 1 : b1 / b2;
            p = p > delta ? p - delta : 0;
            tieToT1 = true;
         }
         erase(it);
         pushBack(pid, T2);
         return;
      }
      pushBack(pid, T1);  // not seen recently: fresh
      trimGhosts();
   }

   // Demotion/promotion into this tier: resident here, but not accessed.
   void onMigrateIn(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      auto it = where.find(pid);
      if (it != where.end()) {
         Which w = it->second.which;
         if (w == T1 || w == T2)
            return;  // already resident
         erase(it);  // ghost here: it was known, so it is not "fresh"
         pushBack(pid, T2);
         return;
      }
      pushBack(pid, T1);
      trimGhosts();
   }

   // Leaves this tier (evicted, demoted or promoted away): becomes a ghost.
   void onRemove(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      auto it = where.find(pid);
      if (it == where.end())
         return;
      Which w = it->second.which;
      if (w == B1 || w == B2)
         return;  // already a ghost
      erase(it);
      pushBack(pid, w == T1 ? B1 : B2);
      trimGhosts();
   }

   bool needsOnAccess() const override { return true; }

   // A resident page was accessed again: it is now "frequent".
   void onAccess(PID pid, bool) override {
      std::lock_guard<std::mutex> g(mutex);
      auto it = where.find(pid);
      if (it == where.end())
         return;
      Which w = it->second.which;
      if (w == T1 || w == T2)
         promoteToT2(it);
   }

   // Victims in ARC's order: from T1 while |T1| > p (or == p after a B2 hit),
   // else from T2; each list oldest first. `out` already holds what earlier
   // calls of this eviction offered, so rebuild that same sequence and continue
   // after it; wrap around if we ran out.
   void selectVictims(u64 n, vector<PID>& out) override {
      std::lock_guard<std::mutex> g(mutex);
      u64 resident = size(T1) + size(T2);
      u64 skip = out.size() < resident ? out.size() : 0;
      auto it1 = lists[T1].begin();
      auto it2 = lists[T2].begin();
      u64 left1 = size(T1), left2 = size(T2);
      for (u64 i = 0; i < skip + n; ++i) {
         if (left1 == 0 && left2 == 0)
            break;
         bool fromT1 = left1 > 0 && (left1 > p || (tieToT1 && left1 == p) || left2 == 0);
         PID pid;
         if (fromT1) {
            pid = *it1++;
            --left1;
         } else {
            pid = *it2++;
            --left2;
         }
         if (i >= skip)
            out.push_back(pid);
      }
      tieToT1 = false;
   }

   // Promotion scan: the frequent pages (T2) first, most recent first, then T1.
   void scanResident(u64 batch, const function<void(PID)>& fn) override {
      vector<PID> hot;
      {
         std::lock_guard<std::mutex> g(mutex);
         for (Which w : {T2, T1})
            for (auto it = lists[w].rbegin(); it != lists[w].rend() && hot.size() < batch; ++it)
               hot.push_back(*it);
      }
      for (PID pid : hot)  // outside the lock: fn must be free to take page locks
         fn(pid);
   }
};
