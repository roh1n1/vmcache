#pragma once
// WATT: Write-Aware Timestamp Tracking (Vöhringer & Leis, VLDB 2023).
//
// Follows WATT_RANDOMHeap_N_EVICT_HISTORY in the WATT simulator
// (itodnerd/WATT-simulate, algos/WATT.hpp + WATT.cpp) with the parameters of the
// paper's default configuration (Section 4.3):
//   * every page logs the epoch of its last 8 accesses and last 4 writes (a
//     write is logged in both); a page logs a new timestamp only if its newest
//     one is from an earlier epoch (this is what keeps hot pages from being
//     written on every access)
//   * the epoch advances once every (tier capacity / 4) pages that enter the
//     tier, i.e. 4 epochs per full replacement of the cache
//   * subfrequency i (newest = 0) of a log is min(i+1 over age, 1) with age =
//     now - t_i + 1, except the newest entry which counts 0.1 instead of 1
//     (dampening); the value of a log is the max over i
//   * page value = value(access log) + write weight * value(write log)
//   * to evict: sample 8 random resident pages and evict the lowest value
// Like the simulator's "WATT" run, the log of a page that left the cache is not
// kept (Z=0): only lru_k2_z-1 keeps history for evicted pages.
//
// Adaptation to vmcache-n:
//  * The logs live in one 64-byte tracker per PID, in a flat array mapped lazily
//    (one for all tiers: a page is in one tier at a time and its tracker is
//    reset when it enters one). Same lock-free layout as the paper's PageTracker
//    (Listing 1): cyclic insertion with a head index, relaxed/release atomics, no
//    lock. The races the paper describes are harmless for ranking.
//  * The resident set and the random sampling are the same as hyperbolic.hpp.
//  * A page entering a tier by fault-in starts with one logged access; the
//    mechanism does not say whether that first access was a write, so it is logged
//    as a read. A page arriving by migration (onMigrateIn) gets one logged access
//    too (otherwise an empty log would make it the first victim) and its old log
//    is dropped: epochs of different tiers are not comparable.
//  * Parameters (environment): WATT_SAMPLE (8), WATT_EPOCHS (4),
//    WATT_WRITE_WEIGHT (4, the paper's value; the simulator's WATT run uses 1),
//    WATT_DAMPENING (0.1).
//  * Memory: 64 bytes per PID that was ever resident (about 1.5% of the data),
//    not freed on eviction.

#include <atomic>
#include <sys/mman.h>
#include <unordered_set>

struct alignas(64) WattTracker {
   static constexpr int KR = 8;  // access log length
   static constexpr int KW = 4;  // write log length
   std::atomic<u32> access[KR];  // epoch of the access, 0 = empty slot
   std::atomic<u32> write[KW];
   std::atomic<u8> accessHead;   // slot of the newest entry
   std::atomic<u8> writeHead;
};

// The tracker array for all PIDs; zero-filled = no history. Created on first use.
static WattTracker* sharedWattTrackers(u64 virtCount) {
   static WattTracker* trackers = nullptr;
   if (!trackers) {
      void* p = mmap(NULL, virtCount * sizeof(WattTracker), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
         cerr << "WATT: cannot map " << (virtCount * sizeof(WattTracker) >> 20) << " MB of trackers" << endl;
         exit(EXIT_FAILURE);
      }
      trackers = (WattTracker*)p;
   }
   return trackers;
}

struct WattPolicy : ReplacementPolicy {
   ResidentPageSet residentSet;
   WattTracker* trackers;
   std::atomic<u32> epoch;       // starts at 1: 0 means "empty" in a log
   std::atomic<u64> entered;     // pages that entered this tier
   u64 epochSize;                // pages entering per epoch
   u64 sampleSize;
   float writeWeight, dampening;

   WattPolicy(u64 maxCount, WattTracker* t, u64 sample, u64 epochsPerFull, float wWeight, float damp)
       : residentSet(maxCount), trackers(t), epoch(1), entered(0),
         epochSize(epochsPerFull ? std::max<u64>(1, maxCount / epochsPerFull) : 1),
         sampleSize(sample ? sample : 1), writeWeight(wWeight), dampening(damp) {}

   const char* name() const override { return "watt"; }

   // Log `now` as the newest entry unless it already is (paper Listing 1).
   template <int K>
   static void track(std::atomic<u32>* log, std::atomic<u8>& head, u32 now) {
      u8 old = head.load(std::memory_order_relaxed);
      if (log[old].load(std::memory_order_relaxed) == now)
         return;
      u8 pos = (old + 1) % K;
      log[pos].store(now, std::memory_order_release);
      head.store(pos, std::memory_order_release);
   }

   // Value of one log: max over i of min(weight_i / age_i, 1), newest first.
   template <int K>
   float logValue(const std::atomic<u32>* log, u8 head, u32 now) const {
      float best = 0;
      u32 idx = head % K;
      for (int i = 0; i < K; i++) {
         u32 t = log[idx].load(std::memory_order_relaxed);
         if (t == 0)
            break;
         float age = (float)((now > t ? now - t : 0) + 1);
         float f = (i == 0 ? dampening : (float)(i + 1)) / age;
         best = std::max(best, std::min(f, 1.0f));
         idx = (idx + K - 1) % K;
      }
      return best;
   }

   float pageValue(PID pid, u32 now) const {
      const WattTracker& t = trackers[pid];
      float v = logValue<WattTracker::KR>(t.access, t.accessHead.load(std::memory_order_relaxed), now);
      if (writeWeight == 0)
         return v;
      return v + writeWeight * logValue<WattTracker::KW>(t.write, t.writeHead.load(std::memory_order_relaxed), now);
   }

   // The page just entered this tier: drop its old log, log one access, count
   // it towards the epoch.
   void enter(PID pid) {
      WattTracker& t = trackers[pid];
      for (int i = 0; i < WattTracker::KR; i++)
         t.access[i].store(0, std::memory_order_relaxed);
      for (int i = 0; i < WattTracker::KW; i++)
         t.write[i].store(0, std::memory_order_relaxed);
      t.accessHead.store(0, std::memory_order_relaxed);
      t.writeHead.store(0, std::memory_order_relaxed);
      track<WattTracker::KR>(t.access, t.accessHead, epoch.load(std::memory_order_relaxed));
      residentSet.insert(pid);
      if (entered.fetch_add(1, std::memory_order_relaxed) % epochSize == epochSize - 1)
         epoch.fetch_add(1, std::memory_order_relaxed);
   }

   void onInsert(PID pid) override { enter(pid); }
   void onMigrateIn(PID pid) override { enter(pid); }
   void onRemove(PID pid) override { residentSet.remove(pid); }

   bool needsOnAccess() const override { return true; }

   void onAccess(PID pid, bool isWrite) override {
      WattTracker& t = trackers[pid];
      u32 now = epoch.load(std::memory_order_relaxed);
      track<WattTracker::KR>(t.access, t.accessHead, now);  // a write counts as an access too
      if (isWrite)
         track<WattTracker::KW>(t.write, t.writeHead, now);
   }

   // One victim per sample: the lowest page value among sampleSize random pages.
   void selectVictims(u64 n, vector<PID>& out) override {
      thread_local std::mt19937_64 rng(std::hash<std::thread::id>{}(std::this_thread::get_id()));
      std::unordered_set<PID> chosen(out.begin(), out.end());
      u32 now = epoch.load(std::memory_order_relaxed);
      for (u64 k = 0; k < n; k++) {
         bool have = false;
         PID best = 0;
         float bestValue = 0;
         u64 sampled = 0;
         // Bounded: an almost-empty pool would otherwise spin forever here.
         for (u64 tries = 0; sampled < sampleSize && tries < 64 * sampleSize; tries++) {
            u64 pid = residentSet.ht[rng() & residentSet.mask].pid.load();
            if (pid == ResidentPageSet::empty || pid == ResidentPageSet::tombstone)
               continue;
            if (chosen.count(pid))
               continue;
            sampled++;
            float v = pageValue(pid, now);
            if (!have || v < bestValue) {
               have = true;
               best = pid;
               bestValue = v;
            }
         }
         if (!have)
            break;  // the caller retries if we return fewer than n
         out.push_back(best);
         chosen.insert(best);
      }
   }

   // Promotion scan: sequential window like CLOCK's, hottest first, i.e. highest
   // page value first.
   void scanResident(u64 batch, const function<void(PID)>& fn) override {
      u32 now = epoch.load(std::memory_order_relaxed);
      vector<std::pair<float, PID>> window;
      residentSet.iterateClockBatch(batch, [&](PID pid) { window.push_back({pageValue(pid, now), pid}); });
      std::sort(window.begin(), window.end(), [](auto& a, auto& b) { return a.first > b.first; });
      for (auto& w : window)
         fn(w.second);
   }
};
