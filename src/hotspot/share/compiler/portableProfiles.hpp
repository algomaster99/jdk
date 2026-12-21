#ifndef SHARE_COMPILER_PORTABLEPROFILES_HPP
#define SHARE_COMPILER_PORTABLEPROFILES_HPP

#include "memory/allStatic.hpp"
#include "utilities/exceptions.hpp"

// Portable profiles: a text file of the methods a run executed, with which way their branches went
// and where they saw null. It holds no counts, tiers or classes, so any JDK can read it.
//   -XX:PortableProfileOutput=<file>  at exit, writes the profile of this run
//   -XX:PortableProfile=<file>        in -Xshare:dump with -XX:+AOTClassLinking, stores it as training data
// A method line, <class>.<name><signature>, is followed by facts about bytecodes, by bytecode index (bci):
//   @<bci> branch always|never|mixed <P>%   the jump was always taken, never taken, or taken P% of the time
//   @<bci> <kind> null_seen                  the type check or call at bci saw null
// For example:
//   com/google/zxing/common/BitArray.getNextSet(I)I
//     @36 branch mixed 62%
//     @48 branch always
//   com/google/zxing/MultiFormatReader.setHints(Ljava/util/Map;)V
//     @44 type_check null_seen
// The dump-time JDK turns the facts into MethodData counts of its own (see create_training_data).
class PortableProfiles : AllStatic {
 public:
  static void write();
  // In -Xshare:dump, loads the profile's classes and stores each method's facts as training data.
  static void create_training_data(TRAPS);
};

#endif // SHARE_COMPILER_PORTABLEPROFILES_HPP
