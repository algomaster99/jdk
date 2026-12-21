#ifndef SHARE_COMPILER_PORTABLEPROFILES_HPP
#define SHARE_COMPILER_PORTABLEPROFILES_HPP

#include "memory/allStatic.hpp"
#include "utilities/exceptions.hpp"

// Portable profiles: a text file of the methods a run executed, with how often their calls ran, which
// classes they saw and which way their branches went. It holds no counts or tiers, so any JDK can read it.
// The facts follow Wade et al., "Exploring Impact of Profile Data on Code Quality in the HotSpot JVM"
// (TECS 2019): inlining and UseTypeProfile are the optimizations that gain most from profile data, and
// branch-taken counts and nulls seen are among the profile data its C2 hooks cover.
//   -XX:PortableProfileOutput=<file>  at exit, writes the profile of this run
//   -XX:PortableProfile=<file>        in -Xshare:dump with -XX:+AOTClassLinking, stores it as training data
// A method line, <class>.<name><signature>, is followed by facts about bytecodes, by bytecode index (bci):
//   @<bci> branch taken=<share>
//   @<bci> call freq=<freq>                                                static, special or dynamic call
//   @<bci> virtual_call freq=<freq> [classes=<classes> [dominant=<class>]]
//   @<bci> type_check [null=yes] [classes=<classes>]                       checkcast, instanceof or aastore
// with these attributes:
//   taken=always|never|<P>%        how often the jump was taken
//   freq=often|sometimes|rarely    how often the call ran per invocation of the method
//   null=yes                       the check saw null; without classes, it saw nothing else
//   classes=<class>[,<class>...]   it saw these classes and no other
//   classes=many                   it saw more classes than HotSpot records, or one without a stable name
//                                  (a hidden class). A call without classes= ran, but no class was recorded.
//   dominant=<class>               of the many classes, this one had nearly all runs, enough for C2 to inline
//                                  its method (TypeProfileMajorReceiverPercent)
// A branch, call or type check without a line did not run while it was profiled. For example:
//   com/google/zxing/common/BitArray.getNextSet(I)I
//     @36 branch taken=62%
//     @48 branch taken=always
//   com/google/zxing/Binarizer.getWidth()I
//     @4 virtual_call freq=often classes=many dominant=com/google/zxing/RGBLuminanceSource
// The dump-time JDK turns the facts into MethodData counts of its own (see create_training_data).
// Switch cases and exception handlers are not recorded; it gives them values C2 does not speculate on.
class PortableProfiles : AllStatic {
 public:
  static void write();
  // In -Xshare:dump, loads the profile's classes and stores each method's facts as training data.
  static void create_training_data(TRAPS);
};

#endif // SHARE_COMPILER_PORTABLEPROFILES_HPP
