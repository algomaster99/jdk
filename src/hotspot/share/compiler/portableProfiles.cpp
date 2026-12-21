#include "classfile/symbolTable.hpp"
#include "classfile/systemDictionary.hpp"
#include "classfile/vmClasses.hpp"
#include "compiler/compiler_globals.hpp"
#include "compiler/portableProfiles.hpp"
#include "logging/log.hpp"
#include "memory/resourceArea.hpp"
#include "oops/instanceKlass.hpp"
#include "oops/method.inline.hpp"
#include "oops/methodData.hpp"
#include "oops/objArrayKlass.hpp"
#include "oops/trainingData.hpp"
#include "runtime/globals.hpp"
#include "runtime/handles.inline.hpp"
#include "runtime/mutexLocker.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/istream.hpp"
#include "utilities/ostream.hpp"

static bool is_blank(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static GrowableArray<Method*>* _executed = nullptr;

static void collect_executed(Method* m) {
  if ((m->highest_comp_level() > CompLevel_none || m->method_data() != nullptr) &&
      !m->is_native() && !m->method_holder()->is_hidden()) {
    _executed->append(m);
  }
}

// The name written for the kind of entry pd, e.g. "type_check" for checkcast, instanceof and aastore.
static const char* kind_name(ProfileData* pd) {
  if (pd->is_VirtualCallData()) return "virtual_call";
  if (pd->is_ReceiverTypeData()) return "type_check";
  assert(pd->is_CounterData(), "no other kind is written");
  return "call";
}

// Whether k's name means the same class in another run. A hidden class has its address in its name.
static bool has_stable_name(Klass* k) {
  if (k->is_objArray_klass()) {
    k = ObjArrayKlass::cast(k)->bottom_klass();
  }
  return !k->is_hidden();
}

// How often a call that ran this many times ran per invocation, by the limits C2 inlines with.
static const char* call_level(MethodData* mdo, double runs) {
  double freq = runs / MAX2(mdo->invocation_count(), 1);
  if (freq >= InlineFrequencyRatio) return "often";
  if (freq >= MinInlineFrequencyRatio) return "sometimes";
  return "rarely";
}

// The share of runs, in percent, from which C2 inlines the most frequent class of a polymorphic call.
static int major_receiver_percent() {
  return COMPILER2_PRESENT((int)TypeProfileMajorReceiverPercent) NOT_COMPILER2(90);
}

// Writes the line of a type check or virtual call: null=, freq=, classes= and dominant=, as far as they apply.
static void write_receivers(outputStream* out, MethodData* mdo, ReceiverTypeData* rd) {
  bool is_call = rd->is_VirtualCallData();
  bool null_seen = !is_call && rd->null_seen();
  uint seen = 0;
  double runs = MAX2(rd->count(), 0);
  bool all_named = true;
  Klass* dominant = nullptr;  // the most frequent class
  uint dominant_runs = 0;
  for (uint row = 0; row < rd->row_limit(); row++) {
    Klass* k = rd->receiver(row);
    if (k != nullptr) {
      seen++;
      runs += rd->receiver_count(row);
      all_named = all_named && has_stable_name(k);
      if (dominant == nullptr || rd->receiver_count(row) > dominant_runs) {
        dominant = k;
        dominant_runs = rd->receiver_count(row);
      }
    }
  }
  bool ran = seen > 0 || rd->count() > 0;  // on an object: a type check that saw only null has neither
  if (!ran && !null_seen) {
    return;  // not run while profiled
  }
  out->print("    @%d %s", rd->bci(), kind_name(rd));
  if (is_call) {
    out->print(" freq=%s", call_level(mdo, runs));
  }
  if (null_seen) {
    out->print(" null=yes");
  }
  // count is the overflow counter only once every row is taken. Before that, it counts null receivers.
  bool overflowed = seen == rd->row_limit() && rd->count() > 0;
  if (is_call && seen == 0) {
    // HotSpot counted the call without recording a class, e.g. because the target is final.
  } else if (ran && (seen == 0 || overflowed || !all_named)) {
    out->print(" classes=many");
    if (is_call && has_stable_name(dominant) && 100.0 * dominant_runs >= major_receiver_percent() * runs) {
      out->print(" dominant=%s", dominant->name()->as_C_string());
    }
  } else if (ran) {
    const char* separator = " classes=";
    for (uint row = 0; row < rd->row_limit(); row++) {
      if (rd->receiver(row) != nullptr) {
        out->print("%s%s", separator, rd->receiver(row)->name()->as_C_string());
        separator = ",";
      }
    }
  }
  out->cr();
}

// Writes m's line and the facts in its MethodData.
static void write_method(outputStream* out, Method* m) {
  out->print_cr("%s.%s%s", m->method_holder()->name()->as_C_string(),
                m->name()->as_C_string(), m->signature()->as_C_string());
  MethodData* mdo = m->method_data();
  if (mdo == nullptr) {
    return;
  }
  for (ProfileData* pd = mdo->first_data(); mdo->is_valid(pd); pd = mdo->next_data(pd)) {
    if (pd->is_BranchData()) {
      julong taken = pd->as_BranchData()->taken();
      julong not_taken = pd->as_BranchData()->not_taken();
      if (taken + not_taken == 0) {
        continue;  // not run while profiled
      } else if (not_taken == 0) {
        out->print_cr("    @%d branch taken=always", pd->bci());
      } else if (taken == 0) {
        out->print_cr("    @%d branch taken=never", pd->bci());
      } else {
        int percent = clamp((int)((100 * taken + (taken + not_taken) / 2) / (taken + not_taken)), 1, 99);
        out->print_cr("    @%d branch taken=%d%%", pd->bci(), percent);
      }
    } else if (pd->is_ReceiverTypeData()) {
      write_receivers(out, mdo, pd->as_ReceiverTypeData());
    } else if (pd->is_CounterData() && pd->as_CounterData()->count() > 0) {
      out->print_cr("    @%d %s freq=%s", pd->bci(), kind_name(pd),
                    call_level(mdo, pd->as_CounterData()->count()));
    }
  }
}

void PortableProfiles::write() {
  if (PortableProfileOutput == nullptr) {
    return;
  }
  fileStream out(PortableProfileOutput);
  if (!out.is_open()) {
    warning("Cannot write PortableProfileOutput %s", PortableProfileOutput);
    return;
  }
  ResourceMark rm;
  _executed = new GrowableArray<Method*>(1024);
  SystemDictionary::methods_do(collect_executed);  // collect first: methods_do holds a lock
  for (int i = 0; i < _executed->length(); i++) {
    write_method(&out, _executed->at(i));
  }
  _executed = nullptr;
}

// Splits a line into blank-separated tokens, in place.
class Tokens : public StackObj {
  char* _p;
 public:
  Tokens(char* line) : _p(line) {}
  // The next token, or null at the end of the line.
  char* next() {
    while (*_p != '\0' && is_blank(*_p)) _p++;
    if (*_p == '\0') {
      return nullptr;
    }
    char* token = _p;
    while (*_p != '\0' && !is_blank(*_p)) _p++;
    if (*_p != '\0') {
      *_p++ = '\0';
    }
    return token;
  }
};

// The class named name (e.g. java/lang/String), loaded through the app class loader, or null.
static Klass* load_klass(const char* name, TRAPS) {
  TempNewSymbol sym = SymbolTable::new_symbol(name);
  Handle loader(THREAD, SystemDictionary::java_system_loader());
  Klass* k = SystemDictionary::resolve_or_null(sym, loader, THREAD);
  if (HAS_PENDING_EXCEPTION) {
    CLEAR_PENDING_EXCEPTION;
    return nullptr;
  }
  return k;
}

// The method named <class>.<name><signature>, with its class loaded and linked, or null.
static Method* load_method(char* s, TRAPS) {
  char* dot = strchr(s, '.');
  char* paren = strchr(s, '(');
  if (dot == nullptr || paren == nullptr || dot > paren) {
    return nullptr;
  }
  *dot = '\0';
  Klass* k = load_klass(s, THREAD);
  *dot = '.';
  if (k == nullptr || !k->is_instance_klass()) {
    return nullptr;
  }
  InstanceKlass* ik = InstanceKlass::cast(k);
  ik->link_class(THREAD);
  if (HAS_PENDING_EXCEPTION) {
    CLEAR_PENDING_EXCEPTION;
    return nullptr;
  }
  TempNewSymbol name = SymbolTable::new_symbol(dot + 1, (int)(paren - dot - 1));
  TempNewSymbol signature = SymbolTable::new_symbol(paren);
  return ik->find_method(name, signature);
}

// Makes rd a site that ran n times and saw more classes than it has rows for.
static void set_polymorphic(ReceiverTypeData* rd, int n) {
  for (uint row = 0; row < rd->row_limit(); row++) {
    rd->clear_row(row);
  }
  if (!rd->is_VirtualCallData() && rd->row_limit() >= 2) {
    // C2 takes a type check with null_seen and no class to be always null. Two classes and a count
    // tell it that objects were seen too, without a single class to speculate on. Which two does
    // not matter: with one run each out of n, C2 does not test for them.
    rd->set_receiver(0, vmClasses::Object_klass());
    rd->set_receiver_count(0, 1);
    rd->set_receiver(1, vmClasses::String_klass());
    rd->set_receiver_count(1, 1);
  }
  rd->set_count(n);
}

// Makes rd a virtual call that ran n times, nearly always on major, but also on other classes.
static void set_dominant(ReceiverTypeData* rd, Klass* major, int n) {
  // Halfway between C2's limit and always.
  int major_runs = (int)((jlong)n * (major_receiver_percent() + 100) / 200);
  int other_runs = n - major_runs;
  set_polymorphic(rd, n);
  if (rd->row_limit() < 2 || other_runs < 2) {
    return;  // no room for the other classes, or too few runs to tell (a call that ran rarely)
  }
  // The others need a row and an overflow count. With major alone, C2 adds the overflow count to it, takes
  // the call as monomorphic and traps on any other class. Which class fills the second row does not matter.
  Klass* other = major == vmClasses::Object_klass() ? vmClasses::String_klass() : vmClasses::Object_klass();
  rd->set_receiver(0, major);
  rd->set_receiver_count(0, (uint)major_runs);
  rd->set_receiver(1, other);
  rd->set_receiver_count(1, 1);
  rd->set_count(other_runs - 1);
}

// Makes rd a site that ran n times and saw only these classes.
static void set_classes(ReceiverTypeData* rd, GrowableArray<Klass*>* classes, int n) {
  for (uint row = 0; row < rd->row_limit(); row++) {
    rd->clear_row(row);
  }
  for (int i = 0; i < classes->length(); i++) {
    rd->set_receiver(i, classes->at(i));
    rd->set_receiver_count(i, (uint)MAX2(n / classes->length(), 1));
  }
}

// Fills in what the profile does not record, so that C2 does not speculate on it. In a mature MethodData,
// an empty entry means "never happened", and C2 would compile it to an uncommon trap.
//   switches     every case ran equally often
//   handlers     all entered
// Branches, calls and type checks stay empty: the profile records those, so one without a fact did not run.
static void set_neutral(MethodData* mdo, int n) {
  MutexLocker ml(mdo->extra_data_lock(), Mutex::_no_safepoint_check_flag);
  for (ProfileData* pd = mdo->first_data(); mdo->is_valid(pd); pd = mdo->next_data(pd)) {
    if (pd->is_MultiBranchData()) {
      MultiBranchData* sd = pd->as_MultiBranchData();
      uint count = (uint)MAX2(n / (sd->number_of_cases() + 1), 1);
      sd->set_default_count(count);
      for (int i = 0; i < sd->number_of_cases(); i++) {
        sd->set_count_at(i, count);
      }
    }
  }
  if (ProfileExceptionHandlers) {
    ExceptionTable table(mdo->method());
    for (int i = 0; i < table.length(); i++) {
      BitData* handler = mdo->exception_handler_bci_to_data_or_null(table.handler_pc(i));
      if (handler != nullptr) {
        handler->set_exception_handler_entered();
      }
    }
  }
}

// m's MethodData, made with training data and n invocations, or null.
static MethodData* make_method_data(Method* m, int n, TRAPS) {
  methodHandle mh(THREAD, m);
  if (MethodTrainingData::make(mh) == nullptr) {
    return nullptr;
  }
  if (mh->method_data() == nullptr) {
    Method::build_profiling_method_data(mh, THREAD);
    if (HAS_PENDING_EXCEPTION) {
      CLEAR_PENDING_EXCEPTION;
    }
  }
  MethodData* mdo = mh->method_data();
  if (mdo != nullptr) {
    mdo->invocation_counter()->set((uint)n);
    set_neutral(mdo, n);
  }
  return mdo;
}

// The runs to give a call with this level in a method with n invocations, or 0 if there is no such level.
// C2 only looks at the ratio runs / n, so each level gets a ratio on the same side of C2's limits as the
// one call_level() measured. n is 1000 with the default flags (see create_training_data), which gives:
//   often      n      = 1000 runs, ratio 1.0    at least InlineFrequencyRatio (0.25): larger inlining limit
//   sometimes  n / 10 =  100 runs, ratio 0.1    between the two limits: normal inlining limit
//   rarely     1      =    1 run,  ratio 0.001  below MinInlineFrequencyRatio (0.0085): C2 may not inline it,
//                                               but unlike with 0 runs, it does not take it as never reached
static int runs_for_level(const char* level, int n) {
  if (level == nullptr) return 0;
  if (strcmp(level, "often") == 0) return n;
  if (strcmp(level, "sometimes") == 0) return n / 10;
  if (strcmp(level, "rarely") == 0) return 1;
  return 0;
}

// The attr=value pairs of a fact line. An attribute that is not on the line is null.
class Attributes : public StackObj {
 public:
  char* freq = nullptr;
  char* taken = nullptr;
  char* null = nullptr;
  char* classes = nullptr;
  char* dominant = nullptr;

  // Reads the rest of the line; false if something on it is not a known attribute.
  bool parse(Tokens* t) {
    for (char* attr = t->next(); attr != nullptr; attr = t->next()) {
      char* value = strchr(attr, '=');
      if (value == nullptr) {
        return false;
      }
      *value++ = '\0';
      if (strcmp(attr, "freq") == 0) {
        freq = value;
      } else if (strcmp(attr, "taken") == 0) {
        taken = value;
      } else if (strcmp(attr, "null") == 0) {
        null = value;
      } else if (strcmp(attr, "classes") == 0) {
        classes = value;
      } else if (strcmp(attr, "dominant") == 0) {
        dominant = value;
      } else {
        return false;
      }
    }
    return true;
  }
};

// Sets bd from taken=always|never|<P>%, with n runs; false if the value is none of these.
static bool apply_branch(BranchData* bd, const char* value, int n) {
  int p;
  if (value == nullptr) {
    return false;
  } else if (strcmp(value, "always") == 0) {
    p = 100;
  } else if (strcmp(value, "never") == 0) {
    p = 0;
  } else if (value[0] >= '0' && value[0] <= '9') {
    p = clamp(atoi(value), 1, 99);
  } else {
    return false;
  }
  uint taken = (uint)((jlong)n * p / 100);
  bd->set_taken(taken);
  bd->set_not_taken((uint)n - taken);
  return true;
}

// Applies an "@<bci> <kind> <attr>=<value>..." line to mdo, with n runs per bytecode, or fewer for a call that
// ran less often; false if it does not fit mdo.
static bool apply_fact(MethodData* mdo, int bci, const char* kind, Tokens* t, int n, TRAPS) {
  Attributes a;
  if (!a.parse(t)) {
    return false;
  }
  bool is_virtual_call = strcmp(kind, "virtual_call") == 0;
  bool is_call = is_virtual_call || strcmp(kind, "call") == 0;
  int runs = is_call ? runs_for_level(a.freq, n) : n;
  if (runs == 0) {
    return false;
  }
  // Load the classes before taking the lock: loading can run Java code and reach a safepoint.
  bool many = a.classes != nullptr && strcmp(a.classes, "many") == 0;
  GrowableArray<Klass*> classes;  // with many, only the dominant class, if there is one
  bool all_loaded = true;
  for (char* name = many ? a.dominant : a.classes; name != nullptr; ) {
    char* comma = strchr(name, ',');
    if (comma != nullptr) {
      *comma = '\0';
    }
    Klass* k = load_klass(name, THREAD);
    if (k != nullptr) {
      classes.append(k);
    } else {
      all_loaded = false;
    }
    name = comma != nullptr ? comma + 1 : nullptr;
  }
  MutexLocker ml(mdo->extra_data_lock(), Mutex::_no_safepoint_check_flag);
  ProfileData* pd = mdo->bci_to_data(bci);
  if (pd == nullptr) {
    return false;
  }
  if (strcmp(kind, "branch") == 0 && pd->is_BranchData()) {
    return apply_branch(pd->as_BranchData(), a.taken, n);
  }
  if (strcmp(kind, "call") == 0 && pd->is_CounterData() && !pd->is_ReceiverTypeData()) {
    pd->as_CounterData()->set_count(runs);
    return true;
  }
  if ((!is_virtual_call && strcmp(kind, "type_check") != 0) || !pd->is_ReceiverTypeData() ||
      is_virtual_call != pd->is_VirtualCallData()) {
    return false;
  }
  ReceiverTypeData* rd = pd->as_ReceiverTypeData();
  if (!is_virtual_call) {
    if (a.null != nullptr) {
      rd->set_null_seen();
    }
    if (a.classes == nullptr) {
      return a.null != nullptr;  // saw only null
    }
  }
  if (!all_loaded || (uint)classes.length() > rd->row_limit()) {
    // Some class is missing here. Still record that the site ran, or C2 takes it as never reached.
    set_polymorphic(rd, runs);
    return false;
  }
  if (classes.is_empty()) {
    set_polymorphic(rd, runs);
  } else if (!many) {
    set_classes(rd, &classes, runs);
  } else if (is_virtual_call && classes.length() == 1) {
    set_dominant(rd, classes.at(0), runs);
  } else {
    set_polymorphic(rd, runs);
    return false;
  }
  return true;
}

void PortableProfiles::create_training_data(TRAPS) {
  if (PortableProfile == nullptr) {
    return;
  }
  if (!TrainingData::need_data()) {
    warning("PortableProfile needs -XX:+AOTClassLinking to store training data in the archive");
    return;
  }
  FileInput input(PortableProfile);
  if (!input.is_open()) {
    warning("Cannot open PortableProfile %s", PortableProfile);
    return;
  }
  // Invocations per method and runs per bytecode: the fewest this JDK's policy treats as a mature profile.
  // The profile has no counts, unlike a training run's MDO, and C2 ignores an immature MDO.
  // In a mature one, C2 takes a branch or call without a count as never reached (see also set_neutral).
  const int n = MAX2((int)(Tier4InvocationThreshold * ProfileMaturityPercentage / 100), 100);
  inputStream in(&input);
  Method* method = nullptr;  // the method of the last method line, or null if it was not found
  MethodData* mdo = nullptr;
  int methods = 0, missing_methods = 0, facts = 0, missing_facts = 0;
  for (; !in.done(); in.next()) {
    ResourceMark rm(THREAD);
    char* line = in.current_line();
    bool has_attribute = strchr(line, '=') != nullptr;
    Tokens t(line);
    char* first = t.next();
    if (first == nullptr || first[0] == '#') {
      continue;
    }
    if (!is_blank(line[0])) {  // <class>.<name><signature>
      method = load_method(first, THREAD);
      mdo = nullptr;
      if (method == nullptr) {
        missing_methods++;
      } else {
        methods++;
      }
      continue;
    }
    if (first[0] == '@' && !has_attribute) {
      // Skipping only such lines would leave their methods without facts, which C2 takes as never run.
      warning("PortableProfile %s is not in this JDK's format (attr=value facts); record it again", PortableProfile);
      return;
    }
    if (method == nullptr || first[0] != '@') {
      continue;
    }
    if (mdo == nullptr) {
      mdo = make_method_data(method, n, THREAD);
    }
    char* kind = t.next();
    if (mdo != nullptr && kind != nullptr && apply_fact(mdo, atoi(first + 1), kind, &t, n, THREAD)) {
      facts++;
    } else {
      missing_facts++;
    }
  }
  log_info(aot)("PortableProfile: %d methods (%d not found), %d facts (%d not applied), %d runs per bytecode, from %s",
                methods, missing_methods, facts, missing_facts, n, PortableProfile);
}
