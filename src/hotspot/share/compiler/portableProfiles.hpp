#ifndef SHARE_COMPILER_PORTABLEPROFILES_HPP
#define SHARE_COMPILER_PORTABLEPROFILES_HPP

#include "memory/allStatic.hpp"
#include "utilities/exceptions.hpp"

class InstanceKlass;

// A portable profile is a text file listing methods and the highest tier each
// was compiled at, one per line: "com/example/Foo.bar(I)V tier=4". It names
// classes and methods only, so any JDK can read it.
//   -XX:PortableProfileOutput=<file>  at exit, write the methods compiled in this run
//   -XX:PortableProfile=<file>        at startup, read the methods to compile early
class PortableProfiles : AllStatic {
 public:
  static void load(TRAPS);
  static void compile_listed_methods(InstanceKlass* ik, TRAPS);
  static void write();
};

#endif // SHARE_COMPILER_PORTABLEPROFILES_HPP
