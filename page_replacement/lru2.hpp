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
// PageHistory (history.hpp), so it survives eviction and tier migration.
//
// Lazy ordering (why accesses take no lock)
//   t1 = time of a page's most recent access, t2 = the one before (0 = none).
//   A page's key (t2, t1) only ever grows: after an access, t2' = old t1 >= old
//   t2 and t1' > old t1. So a key remembered earlier is never larger than the
//   page's real key. This policy keeps an ordered set of REMEMBERED keys
//   ("snapshots") and fixes them only when it needs a victim:
//     * an access just records itself in PageHistory (lock-free) and does not
//       touch the set at all;
//     * to pick a victim, look at the front of the set. If the front page's
//       snapshot differs from its real key it is stale, so re-key it (it moves
//       back) and look again. The first front entry whose snapshot is current has
//       the smallest real key of all pages, because every other snapshot is
//       <= its real key and >= this one. Same victim as a set kept exactly
//       up to date, but the worker threads no longer queue on one mutex for every
//       page access (the earlier version took the lock in onAccess and made a
//       40-warehouse run 5 to 10 times slower than CLOCK).
//   The mutex is still taken by onInsert, onMigrateIn, onRemove, selectVictims
//   and scanResident, i.e. per fault, migration and eviction batch, not per access.
//
// Differences from an exactly maintained set:
//   * Two threads recording the same page at the same instant can store t1 in
//     the wrong order (the history is relaxed atomics, see history.hpp), so a key
//     may occasionally shrink; the effect is a victim that is off by one access.
//   * scanResident (promotion hotness) cannot read the back of the set, because
//     recently accessed pages are not re-keyed. It takes the last `batch`
//     entries of the set (the caller already asks for several times the number
//     of pages it wants) and orders them by their real keys, so it finds hot
//     pages among the recently inserted or re-keyed ones, not among all of them.
//
// What counts as an access: a fault-in or new page (onInsert) and every fix of
// a resident page (onAccess). Demotion and promotion (onMigrateIn) are NOT
// accesses and leave the history untouched.
//
// A returned victim stays in the set until the mechanism really evicts or
// demotes it (onRemove); a skipped candidate stays near the front and may be
// offered again.

#include <algorithm>
#include <mutex>
#include <set>
#include <sys/mman.h>
#include <tuple>
#include <unordered_set>

struct Lru2Policy : ReplacementPolicy {
   typedef std::tuple<u64, u64, PID> Key;  // (t2, t1, pid) as remembered when last (re)keyed
   struct Snap {
      u64 t2, t1;  // the remembered key of a page that is in the set; t1 == 0: not in the set
   };

   PageHistory* history;
   Snap* snap;  // indexed by PID, mapped lazily, only touched under the mutex
   std::mutex mutex;
   std::set<Key> byKDistance;  // begin() = smallest remembered key

   explicit Lru2Policy(PageHistory* h) : history(h) {
      void* p = mmap(NULL, history->count * sizeof(Snap), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
         cerr << "Lru2Policy: cannot map snapshot array" << endl;
         exit(EXIT_FAILURE);
      }
      snap = (Snap*)p;  // zero-filled: no page is in the set
   }

   const char* name() const override { return "lru2"; }

   // Put pid in the set under key (t2, t1), replacing its old entry. Caller holds mutex.
   void setKey(PID pid, u64 t1, u64 t2) {
      Snap& s = snap[pid];
      if (s.t1 != 0)
         byKDistance.erase(Key(s.t2, s.t1, pid));
      s.t2 = t2;
      s.t1 = t1;
      byKDistance.insert(Key(t2, t1, pid));
   }

   // Fault-in or new page: this is an access, and any history is restored.
   void onInsert(PID pid) override {
      u64 t1, t2;
      history->record(pid, t1, t2);
      std::lock_guard<std::mutex> g(mutex);
      setKey(pid, t1, t2);
   }

   // Demotion/promotion into this tier: resident here, but not accessed.
   void onMigrateIn(PID pid) override {
      u64 t1, t2;
      history->get(pid, t1, t2);
      if (t1 == 0)
         history->record(pid, t1, t2);  // never recorded (should not happen): treat as access
      std::lock_guard<std::mutex> g(mutex);
      setKey(pid, t1, t2);
   }

   // Leaves this tier; its history stays in the shared store.
   void onRemove(PID pid) override {
      std::lock_guard<std::mutex> g(mutex);
      Snap& s = snap[pid];
      if (s.t1 == 0)
         return;
      byKDistance.erase(Key(s.t2, s.t1, pid));
      s.t2 = s.t1 = 0;
   }

   bool needsOnAccess() const override { return true; }

   // No lock: record the access; the set is brought up to date when a victim is needed.
   void onAccess(PID pid, bool) override {
      u64 t1, t2;
      history->record(pid, t1, t2);
   }

   // Best victims first. `out` already holds what earlier calls of this
   // eviction offered, so skip those; start over if everything was offered.
   void selectVictims(u64 n, vector<PID>& out) override {
      std::lock_guard<std::mutex> g(mutex);
      std::unordered_set<PID> offered(out.begin(), out.end());
      if (offered.size() >= byKDistance.size())
         offered.clear();
      // Each re-key moves a page back, so this ends. The bound only guards against
      // accesses that keep making entries stale while we look.
      u64 budget = 4 * byKDistance.size() + n + 16;
      u64 found = 0;
      while (found < n && budget-- > 0) {
         auto it = byKDistance.begin();
         while (it != byKDistance.end() && offered.count(std::get<2>(*it)))
            ++it;
         if (it == byKDistance.end())
            break;
         PID pid = std::get<2>(*it);
         u64 t1, t2;
         history->get(pid, t1, t2);
         const Snap& s = snap[pid];
         if (s.t1 != t1 || s.t2 != t2) {
            setKey(pid, t1, t2);  // stale: the real key is larger, it moves back
            continue;
         }
         out.push_back(pid);
         offered.insert(pid);
         ++found;
      }
   }

   // Promotion scan: look at the last `batch` entries of the set and offer them
   // with the largest real keys first (see the header for why not the whole set).
   void scanResident(u64 batch, const function<void(PID)>& fn) override {
      vector<Key> window;
      {
         std::lock_guard<std::mutex> g(mutex);
         for (auto it = byKDistance.rbegin(); it != byKDistance.rend() && window.size() < batch; ++it) {
            PID pid = std::get<2>(*it);
            u64 t1, t2;
            history->get(pid, t1, t2);
            window.push_back(Key(t2, t1, pid));
         }
      }
      std::sort(window.begin(), window.end(), std::greater<Key>());
      u64 offered = 0;
      for (const Key& k : window) {  // outside the lock: fn must be free to take page locks
         if (offered++ >= batch)
            break;
         fn(std::get<2>(k));
      }
   }
};
