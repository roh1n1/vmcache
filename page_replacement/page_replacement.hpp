#pragma once
// Umbrella header for the page-replacement policies. vmcache-n.cpp includes
// this one file; see policy.hpp for the interface and how to add a policy.

#include "policy.hpp"
#include "clock.hpp"
#include "random.hpp"
#include "lru.hpp"
#include "lean_evict.hpp"
#include "history.hpp"
#include "lru2.hpp"
#include "arc.hpp"
#include "cflru.hpp"
#include "lru_wsr.hpp"
#include "hyperbolic.hpp"
#include "watt.hpp"

// Build the policy named by REPLACEMENT (default "clock") for one tier.
// virtCount = number of PIDs, sizes the shared PageHistory of policies that
// keep access history. Exits with the list of valid names if the name is unknown.
static ReplacementPolicy* makeReplacementPolicy(u64 maxCount, PageState* pageState, u64 virtCount) {
   const char* env = getenv("REPLACEMENT");
   string name = env ? env : "clock";
   if (name == "clock")
      return new ClockPolicy(maxCount, pageState);
   if (name == "random")
      return new RandomPolicy(maxCount);
   if (name == "lru")
      return new LruPolicy();
   if (name == "leanevict")
      return new LeanEvictPolicy(maxCount, pageState);
   if (name == "lru2")
      return new Lru2Policy(sharedPageHistory(virtCount));
   if (name == "arc")
      return new ArcPolicy(maxCount);
   if (name == "cflru") {
      const char* pct = getenv("CFLRU_WINDOW_PCT");  // clean-first window, % of pool
      return new CflruPolicy(maxCount, pct ? atoi(pct) : 30);
   }
   if (name == "lruwsr")
      return new LruWsrPolicy();
   if (name == "hyperbolic") {
      const char* s = getenv("HYPERBOLIC_SAMPLE");  // pages sampled per victim
      return new HyperbolicPolicy(maxCount, virtCount, s ? atoi(s) : 20);
   }
   if (name == "watt") {  // defaults = the paper's configuration
      auto num = [](const char* var, double dflt) { const char* s = getenv(var); return s ? atof(s) : dflt; };
      return new WattPolicy(maxCount, sharedWattTrackers(virtCount), (u64)num("WATT_SAMPLE", 8),
                            (u64)num("WATT_EPOCHS", 4), (float)num("WATT_WRITE_WEIGHT", 4),
                            (float)num("WATT_DAMPENING", 0.1));
   }
   cerr << "unknown REPLACEMENT='" << name << "'; available: clock, random, lru, leanevict, lru2, arc, cflru, lruwsr, hyperbolic, watt" << endl;
   exit(EXIT_FAILURE);
}
