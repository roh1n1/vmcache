#pragma once
// Hyperbolic caching (Blankstein, Sen, Freedman, USENIX ATC 2017).
//
// Follows `hyperbolic` in the WATT simulator (itodnerd/WATT-simulate,
// algos/hyperbolic.hpp). Every resident page remembers the time it entered the
// cache and how often it was accessed since; its priority is
//     priority = accesses / (now - time of entry)
// To evict, SAMPLE a few random resident pages and evict the one with the lowest
// priority (sample size HYPERBOLIC_SAMPLE, default 20, the value the WATT paper
// uses). No list and no global order, so nothing is shared except the clock.
// Like the simulator, nothing is remembered about a page once it has left the
// cache: re-entering resets time and count (no persistent history needed).
//
// Adaptation to vmcache-n:
//  * Per-page (entry time, count) live in a flat array indexed by PID, mapped
//    lazily (anonymous mmap, only touched pages cost memory), one per tier. The
//    resident set is the same lock-free open-addressing table random.hpp samples
//    from. No mutex anywhere.
//  * "Time" is a logical clock that ticks on every access, like the access
//    position in the simulator. It is the one shared cache line; it could be
//    replaced by rdtsc (the argmin does not depend on the unit of time) if it
//    ever shows up as a bottleneck.
//  * The access count is incremented with a plain load+store, not an atomic
//    add: a lost increment on a very hot page does not change which pages are
//    cold.
//  * A page arriving by migration (onMigrateIn) starts over (entry now, count
//    1), as in "time in this tier's cache"; it is not counted as an access.
//  * Sampling probes random slots of the resident table, so a sample can hold
//    fewer than HYPERBOLIC_SAMPLE pages when the table is sparse; the simulator
//    draws distinct positions. Victims already offered in this eviction are
//    excluded.

#include <atomic>
#include <sys/mman.h>
#include <unordered_set>

struct HyperbolicPolicy : ReplacementPolicy {
   struct Meta {
      std::atomic<u64> entry;  // clock value when the page entered this tier
      std::atomic<u64> count;  // accesses since then
   };

   ResidentPageSet residentSet;
   Meta* meta;
   std::atomic<u64> clock;
   u64 sampleSize;

   HyperbolicPolicy(u64 maxCount, u64 virtCount, u64 sample)
       : residentSet(maxCount), clock(0), sampleSize(sample ? sample : 1) {
      void* p = mmap(NULL, virtCount * sizeof(Meta), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
         cerr << "HyperbolicPolicy: cannot map metadata" << endl;
         exit(EXIT_FAILURE);
      }
      meta = (Meta*)p;
   }

   const char* name() const override { return "hyperbolic"; }

   void enter(PID pid, u64 now) {
      meta[pid].entry.store(now, std::memory_order_relaxed);
      meta[pid].count.store(1, std::memory_order_relaxed);
      residentSet.insert(pid);
   }

   // Fault-in or new page: an access.
   void onInsert(PID pid) override {
      enter(pid, clock.fetch_add(1, std::memory_order_relaxed) + 1);
   }

   // Demotion/promotion into this tier: starts over, not an access.
   void onMigrateIn(PID pid) override { enter(pid, clock.load(std::memory_order_relaxed)); }

   void onRemove(PID pid) override { residentSet.remove(pid); }

   bool needsOnAccess() const override { return true; }

   void onAccess(PID pid, bool) override {
      clock.fetch_add(1, std::memory_order_relaxed);
      u64 c = meta[pid].count.load(std::memory_order_relaxed);
      meta[pid].count.store(c + 1, std::memory_order_relaxed);
   }

   // priority = count / age; age is at least 1 so a brand-new page is finite.
   double priority(PID pid, u64 now) const {
      u64 entry = meta[pid].entry.load(std::memory_order_relaxed);
      u64 count = meta[pid].count.load(std::memory_order_relaxed);
      u64 age = now > entry ? now - entry : 1;
      return (double)count / (double)age;
   }

   // One victim per sample: the lowest priority among sampleSize random pages.
   void selectVictims(u64 n, vector<PID>& out) override {
      thread_local std::mt19937_64 rng(std::hash<std::thread::id>{}(std::this_thread::get_id()));
      std::unordered_set<PID> chosen(out.begin(), out.end());
      u64 now = clock.load(std::memory_order_relaxed);
      for (u64 k = 0; k < n; k++) {
         bool have = false;
         PID best = 0;
         double bestPrio = 0;
         u64 sampled = 0;
         // Bounded: an almost-empty pool would otherwise spin forever here.
         for (u64 tries = 0; sampled < sampleSize && tries < 64 * sampleSize; tries++) {
            u64 pid = residentSet.ht[rng() & residentSet.mask].pid.load();
            if (pid == ResidentPageSet::empty || pid == ResidentPageSet::tombstone)
               continue;
            if (chosen.count(pid))
               continue;
            sampled++;
            double pr = priority(pid, now);
            if (!have || pr < bestPrio) {
               have = true;
               best = pid;
               bestPrio = pr;
            }
         }
         if (!have)
            break;  // the caller retries if we return fewer than n
         out.push_back(best);
         chosen.insert(best);
      }
   }

   // Promotion scan: sequential window like CLOCK's, hottest first, i.e. highest
   // priority (accesses per time in the cache) first.
   void scanResident(u64 batch, const function<void(PID)>& fn) override {
      u64 now = clock.load(std::memory_order_relaxed);
      vector<std::pair<double, PID>> window;
      residentSet.iterateClockBatch(batch, [&](PID pid) { window.push_back({priority(pid, now), pid}); });
      std::sort(window.begin(), window.end(), [](auto& a, auto& b) { return a.first > b.first; });
      for (auto& w : window)
         fn(w.second);
   }
};
