#pragma once
// Persistent per-page access history, shared by all tiers.
//
// Policies such as LRU-2 (and later Hyperbolic and WATT) rank pages by their
// past accesses, and the WATT simulator keeps that history for pages that have
// left the cache (LRU_K_Z with Z=-1: unbounded out-of-memory history, restored
// when the page is accessed again). Here that is one flat array indexed by PID.
// The number of PIDs is bounded by the database size, so "unbounded" costs a
// fixed amount, and the array is mapped lazily (anonymous mmap, like virtMem):
// only entries of pages that were ever touched are backed by memory.
//
// One instance for the whole buffer manager, NOT one per tier, so history
// survives demotion and promotion between tiers as well as eviction to SSD.
//
// Entry = the two most recent access times (t1 newest, t2 the one before; 0 =
// none), 16 bytes per page. 64-bit logical times because a 32-bit counter would
// wrap within minutes at millions of accesses per second. Fields are relaxed
// atomics; the owning policy serializes updates of a page under its tier mutex.
// Only a page migrating between tiers can race (stale access vs. migration), in
// which case a time may be off by one access, which is harmless for ranking.
//
// Not standalone: included from page_replacement.hpp inside vmcache-n.cpp.

#include <atomic>
#include <sys/mman.h>

struct PageHistory {
   struct Entry {
      std::atomic<u64> t1;
      std::atomic<u64> t2;
   };

   Entry* entries;
   u64 count;
   std::atomic<u64> clock;

   explicit PageHistory(u64 pageCount) : count(pageCount), clock(0) {
      void* p = mmap(NULL, count * sizeof(Entry), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
         cerr << "PageHistory: cannot map " << (count * sizeof(Entry) >> 20) << " MB" << endl;
         exit(EXIT_FAILURE);
      }
      entries = (Entry*)p;  // zero-filled: no page has any history yet
   }

   // Read a page's history (t1 newest, t2 previous, 0 = none).
   void get(PID pid, u64& t1, u64& t2) const {
      t1 = entries[pid].t1.load(std::memory_order_relaxed);
      t2 = entries[pid].t2.load(std::memory_order_relaxed);
   }

   // Record one access now: t2 <- t1, t1 <- now. Returns the new (t1, t2).
   void record(PID pid, u64& t1, u64& t2) {
      u64 now = clock.fetch_add(1, std::memory_order_relaxed) + 1;
      Entry& e = entries[pid];
      t2 = e.t1.load(std::memory_order_relaxed);
      e.t2.store(t2, std::memory_order_relaxed);
      e.t1.store(now, std::memory_order_relaxed);
      t1 = now;
   }
};

// The single shared instance, created on first use with the number of PIDs.
static PageHistory* sharedPageHistory(u64 pageCount) {
   static PageHistory* history = new PageHistory(pageCount);
   return history;
}
