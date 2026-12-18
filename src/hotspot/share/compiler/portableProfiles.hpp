#ifndef SHARE_COMPILER_PORTABLEPROFILES_HPP
#define SHARE_COMPILER_PORTABLEPROFILES_HPP

#include "compiler/compilerDefinitions.hpp"
#include "memory/allStatic.hpp"
#include "utilities/exceptions.hpp"

class Method;

// Portable profiles: text files listing compiled methods by name.
//   -XX:PortableProfileOutput=<file>  at exit, write each compiled method's tier and MethodData
//   -XX:PortableProfile=<file>        at startup, read methods to compile at their first interpreter report
// A method line can be followed by its MethodData, the profile C2 compiles from: an "mdo" line of
// whole-method counters, then one line per profiled bytecode, starting with its bytecode index (bci).
// For example, for "static double area(Shape s) { if (s == null) return 0; return s.area(); }":
//   com/example/Shapes.area(Lcom/example/Shape;)D tier=4
//     mdo invocations=5120 backedges=0 loops=0 blocks=3 would_profile=1
//     @1 branch taken=5120 not_taken=0
//     @7 virtual_call count=0 com/example/Circle=4900 com/example/Square=220
// The "if" at bci 1 jumped 5120 times and never fell through. The call s.area() at bci 7 ran on a
// Circle 4900 times and on a Square 220 times; count=0 means on no other class. Classes are written
// by name, so another JDK can rebuild the MethodData.
// TODO: we need to describe each an every aspect of the profile format and show that they are JDK independent.
class PortableProfiles : AllStatic {
 public:
  static void load(TRAPS);
  static void write();
  // In -Xshare:dump, loads the profile's classes and stores each listed method's tier and MethodData as training data.
  static void create_training_data(TRAPS);

  // Whether the profile lists m.
  static bool is_listed(const Method* m);
  // The level to compile m at, or CompLevel_none if it is not listed.
  static CompLevel tier_in_readable_profile(const Method* m);
};

#endif // SHARE_COMPILER_PORTABLEPROFILES_HPP
