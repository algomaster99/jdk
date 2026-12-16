#ifndef SHARE_COMPILER_PORTABLEPROFILES_HPP
#define SHARE_COMPILER_PORTABLEPROFILES_HPP

#include "compiler/compilerDefinitions.hpp"
#include "memory/allStatic.hpp"
#include "utilities/exceptions.hpp"

class Method;

// A portable profile is a text file listing compiled methods, one per line:
//   com/example/Foo.bar(I)V tier=4 invocations=5120 backedges=0 decompiles=0
// It names classes and methods only, so any JDK can read it. Only tier is
// required. Unknown keys are skipped, so a v1 file (tier only) still loads.
//
// Counter caveat: invocations and backedges are counted only in the
// interpreter and in tier 2/3 code. Tier 1 and tier 4 code do not count, so
// for a hot method they stop near its compile threshold. They measure how
// long a method took to get hot, not how often it ran. Both saturate at
// InvocationCounter::count_limit.
//   -XX:PortableProfileOutput=<file>  at exit, write the methods compiled in this run
//   -XX:PortableProfile=<file>        at startup, read the methods to compile early
//
// Listed methods are compiled lazily, from their first use. MethodCounters gives a
// listed method a short interpreter notification interval (PortableProfileNotifyFreqLog),
// and CompilationPolicy::common() moves it from the interpreter to start_level() at
// the first notification. Listed methods the run never calls cost nothing.
class PortableProfiles : AllStatic {
 public:
  static void load(TRAPS);
  static void write();

  // Both are false/CompLevel_none before load(). Methods first called before
  // load() keep the default notification interval and are picked up at their
  // next notification.
  static bool is_listed(const Method* m);
  // The level to compile a listed, still interpreted method at, or
  // CompLevel_none if the profile does not list it.
  static CompLevel start_level(const Method* m);
};

#endif // SHARE_COMPILER_PORTABLEPROFILES_HPP
