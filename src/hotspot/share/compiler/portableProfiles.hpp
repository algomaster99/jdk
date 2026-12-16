#ifndef SHARE_COMPILER_PORTABLEPROFILES_HPP
#define SHARE_COMPILER_PORTABLEPROFILES_HPP

#include "memory/allStatic.hpp"
#include "utilities/exceptions.hpp"

class InstanceKlass;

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
class PortableProfiles : AllStatic {
 public:
  static void load(TRAPS);
  static void compile_listed_methods(InstanceKlass* ik, TRAPS);
  static void write();
};

#endif // SHARE_COMPILER_PORTABLEPROFILES_HPP
