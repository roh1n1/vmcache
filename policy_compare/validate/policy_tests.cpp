// Correctness tests for the page-replacement policies (page_replacement/), no benchmark involved.
//
// Each policy is driven directly with a small, fixed sequence of events and its answer is compared with
// the answer worked out by hand from the algorithm's definition (not from our code):
//   * all ten policies: only resident pages are offered as victims, a removed page is never offered again,
//     every page can eventually be evicted, and the promotion scan only returns resident pages
//   * LRU, LRU-WSR, CFLRU, ARC, LRU-2, CLOCK: the exact victim order for a known access sequence
//
// Build and run with run_policy_tests.sh. The test includes vmcache-n.cpp (main renamed) so it uses the
// real policy classes; that file's global buffer manager is created at start-up, which is why the script
// sets BLOCK/VIRTGB/PHYSGB to something tiny.
#define main vmcache_main
#include "../../vmcache-n.cpp"
#undef main

#include <cstdio>
#include <set>

static int fails = 0, passes = 0;

static std::string fmt(const vector<PID>& v) {
   std::string s = "{";
   for (size_t i = 0; i < v.size(); i++) s += (i ? "," : "") + std::to_string(v[i]);
   return s + "}";
}

static void check(bool ok, const std::string& name, const std::string& detail = "") {
   printf("%-5s %-62s %s\n", ok ? "PASS" : "FAIL", name.c_str(), detail.c_str());
   (ok ? passes : fails)++;
}

static const u64 SPACE = 4096;  // PID space of the test

// One policy plus the page states and dirty flags it reads.
struct Rig {
   PageState* ps;
   ReplacementPolicy* pol;
   std::set<PID> dirty;
   Rig(const char* name, u64 maxCount) {
      setenv("REPLACEMENT", name, 1);
      ps = (PageState*)calloc(SPACE, sizeof(PageState));
      for (u64 i = 0; i < SPACE; i++) ps[i].init();
      pol = makeReplacementPolicy(maxCount, ps, SPACE);
      pol->isDirty = [this](PID p) { return dirty.count(p) > 0; };
   }
   void insert(PID p) {
      ps[p].stateAndVersion.store(PageState::sameVersion(0, PageState::Unlocked));
      pol->onInsert(p);
   }
   void access(PID p) {   // what fixS/fixX does: tell the policy, and un-mark the page for CLOCK
      if (pol->needsOnAccess()) pol->onAccess(p, false);
      ps[p].stateAndVersion.store(PageState::sameVersion(0, PageState::Unlocked));
   }
   void remove(PID p) {
      pol->onRemove(p);
      ps[p].init();
   }
   vector<PID> victims(u64 n) {
      vector<PID> out;
      pol->selectVictims(n, out);
      return out;
   }
};

static const char* ALL[] = {"clock", "random", "lru", "leanevict", "lru2", "arc", "cflru", "lruwsr", "hyperbolic", "watt"};

// Properties every policy must have, whatever its algorithm.
static void generic(const char* name) {
   const u64 FIRST = 100, COUNT = 50;
   Rig r(name, 64);
   std::set<PID> resident, removed;
   for (PID p = FIRST; p < FIRST + COUNT; p++) {
      r.insert(p);
      resident.insert(p);
      if (p % 2 == 0) r.dirty.insert(p);
   }
   for (PID p = FIRST; p < FIRST + COUNT; p += 7) r.access(p);

   std::string t = std::string("[") + name + "] ";
   // the promotion scan must only name resident pages, once each
   {
      std::set<PID> seen;
      bool onlyResident = true, noDup = true;
      r.pol->scanResident(32, [&](PID p) {
         onlyResident &= resident.count(p) > 0;
         noDup &= seen.insert(p).second;
      });
      check(onlyResident, t + "promotion scan names only resident pages");
      check(noDup, t + "promotion scan names each page once");
   }
   bool onlyResident = true, neverRemoved = true;
   for (int call = 0; call < 20000 && !resident.empty(); call++) {
      vector<PID> v = r.victims(8);
      for (PID p : v) {
         if (removed.count(p)) neverRemoved = false;       // offered after we removed it
         else if (!resident.count(p)) onlyResident = false; // never inserted
      }
      for (PID p : v) {  // what the mechanism does: evict a candidate that is still evictable
         if (resident.count(p) && r.pol->canEvictInState(PageState::getState(r.ps[p].stateAndVersion.load()))) {
            r.remove(p);
            resident.erase(p);
            removed.insert(p);
         }
      }
   }
   check(onlyResident, t + "victims are always pages that were inserted");
   check(neverRemoved, t + "a removed page is never offered again");
   check(resident.empty(), t + "every page can eventually be evicted",
         resident.empty() ? "" : std::to_string(resident.size()) + " pages never offered");
}

int main() {
   for (const char* name : ALL) generic(name);

   // ---- LRU: the page used longest ago goes first -------------------------------------
   {
      Rig r("lru", 8);
      for (PID p : {1, 2, 3}) r.insert(p);
      r.access(1);   // order oldest->newest: 2, 3, 1
      auto v = r.victims(3);
      check(v == vector<PID>({2, 3, 1}), "[lru] insert 1,2,3 then use 1 => victims 2,3,1", "got " + fmt(v));
      r.remove(2);
      v = r.victims(1);
      check(v == vector<PID>({3}), "[lru] after 2 is removed the next victim is 3", "got " + fmt(v));
   }
   // ---- LRU-WSR: a dirty page gets one second chance ------------------------------------
   {
      Rig r("lruwsr", 8);
      for (PID p : {1, 2, 3}) r.insert(p);
      r.dirty = {1};
      auto v = r.victims(1);   // 1 is oldest but dirty: moved to the recent end, 2 (clean) goes instead
      check(v == vector<PID>({2}), "[lruwsr] oldest page dirty => it is skipped, clean page 2 is the victim", "got " + fmt(v));
   }
   {
      Rig r("lruwsr", 8);
      for (PID p : {1, 2}) r.insert(p);
      r.dirty = {1, 2};
      auto v = r.victims(1);   // both dirty: both get their chance, then the oldest (1) is evicted
      check(v == vector<PID>({1}), "[lruwsr] all pages dirty => after one pass the oldest (1) is the victim", "got " + fmt(v));
   }
   // ---- CFLRU: clean pages first, but only inside the window of the oldest 30% -----------
   {
      unsetenv("CFLRU_WINDOW_PCT");
      auto make = [](std::set<PID> dirty) {
         auto* r = new Rig("cflru", 10);  // window = 3 pages
         for (PID p = 1; p <= 10; p++) r->insert(p);
         r->dirty = dirty;
         return r;
      };
      auto* a = make({1, 3});
      auto v = a->victims(1);
      check(v == vector<PID>({2}), "[cflru] window 1,2,3 with 1,3 dirty => clean page 2 is the victim", "got " + fmt(v));
      auto* b = make({1, 2});
      v = b->victims(1);
      check(v == vector<PID>({3}), "[cflru] window 1,2,3 with 1,2 dirty => clean page 3 is the victim", "got " + fmt(v));
      auto* c = make({1, 2, 3, 4});
      v = c->victims(1);
      check(v == vector<PID>({1}), "[cflru] window all dirty (clean page 5 is outside it) => oldest (1)", "got " + fmt(v));
   }
   // ---- ARC: a page seen twice (frequent) is protected from pages seen once ---------------
   {
      Rig r("arc", 4);
      for (PID p : {1, 2, 3, 4}) r.insert(p);
      r.access(1);   // 1 moves from the recent list to the frequent list
      auto v = r.victims(4);
      check(!v.empty() && v[0] == 2, "[arc] page 1 used twice => the first victim is 2, not 1", "got " + fmt(v));
      check(std::find(v.begin(), v.end(), (PID)1) == v.end() || v.back() == 1,
            "[arc] frequent page 1 is offered only after the once-used pages", "got " + fmt(v));
   }
   // ---- LRU-2: pages used only once go before pages used twice ------------------------------
   {
      Rig r("lru2", 8);
      for (PID p : {201, 202, 203}) r.insert(p);
      r.access(201);   // 201 now has two accesses; 202 and 203 only one
      auto v = r.victims(3);
      check(v == vector<PID>({202, 203, 201}), "[lru2] 201 used twice => victims 202,203 first, then 201", "got " + fmt(v));
   }
   {
      Rig r("lru2", 8);
      for (PID p : {301, 302, 303}) r.insert(p);
      for (PID p : {301, 302, 303}) r.access(p);   // second access of each, in the same order
      auto v = r.victims(3);
      check(v == vector<PID>({301, 302, 303}), "[lru2] all used twice, oldest 2nd-last use first => 301,302,303", "got " + fmt(v));
   }
   // ---- CLOCK: second chance --------------------------------------------------------------
   {
      Rig r("clock", 16);
      for (PID p : {1, 2, 3}) r.insert(p);
      auto first = r.victims(32);   // one full lap of the 32-slot table (maxCount 16 => 32 slots): it only marks pages
      check(first.empty(), "[clock] first sweep marks pages and offers none", "got " + fmt(first));
      auto second = r.victims(32);
      std::set<PID> s(second.begin(), second.end());
      check(s == std::set<PID>({1, 2, 3}), "[clock] second sweep offers all three untouched pages", "got " + fmt(second));
   }
   {
      Rig r("clock", 16);
      for (PID p : {1, 2, 3}) r.insert(p);
      r.victims(32);   // marks all
      r.access(2);     // 2 is used between the sweeps
      auto v = r.victims(32);
      std::set<PID> s(v.begin(), v.end());
      check(s == std::set<PID>({1, 3}), "[clock] page 2 used between sweeps is spared, 1 and 3 offered", "got " + fmt(v));
   }

   printf("\n%d passed, %d failed\n", passes, fails);
   return fails ? 1 : 0;
}
