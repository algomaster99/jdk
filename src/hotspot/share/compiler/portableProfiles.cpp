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
  if (pd->is_CounterData()) return "call";
  return "bit";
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

// Writes the classes seen at a type check or virtual call, or "polymorphic" if they cannot all be named.
static void write_classes(outputStream* out, MethodData* mdo, ReceiverTypeData* rd) {
  uint seen = 0;
  double runs = MAX2(rd->count(), 0);
  bool all_named = true;
  for (uint row = 0; row < rd->row_limit(); row++) {
    Klass* k = rd->receiver(row);
    if (k != nullptr) {
      seen++;
      runs += rd->receiver_count(row);
      all_named = all_named && has_stable_name(k);
    }
  }
  if (seen == 0 && rd->count() <= 0) {
    return;  // not run while profiled, or a type check that saw only null
  }
  // count is the overflow counter only once every row is taken. Before that, it counts null receivers.
  bool overflowed = seen == rd->row_limit() && rd->count() > 0;
  // Only calls have a level, written with a leading blank.
  const char* blank = rd->is_VirtualCallData() ? " " : "";
  const char* level = rd->is_VirtualCallData() ? call_level(mdo, runs) : "";
  if (seen == 0 || overflowed || !all_named) {
    out->print_cr("    @%d %s polymorphic%s%s", rd->bci(), kind_name(rd), blank, level);
    return;
  }
  out->print("    @%d %s classes%s%s", rd->bci(), kind_name(rd), blank, level);
  for (uint row = 0; row < rd->row_limit(); row++) {
    if (rd->receiver(row) != nullptr) {
      out->print(" %s", rd->receiver(row)->name()->as_C_string());
    }
  }
  out->cr();
}

// Writes which cases of a switch ran, by their index in the bytecode.
static void write_switch(outputStream* out, MultiBranchData* sd) {
  bool any = sd->default_count() > 0;
  for (int i = 0; i < sd->number_of_cases() && !any; i++) {
    any = sd->count_at(i) > 0;
  }
  if (!any) {
    return;  // not run while profiled
  }
  out->print("    @%d switch hit", sd->bci());
  for (int i = 0; i < sd->number_of_cases(); i++) {
    if (sd->count_at(i) > 0) {
      out->print(" %d", i);
    }
  }
  if (sd->default_count() > 0) {
    out->print(" default");
  }
  out->cr();
}

// Writes the exception handlers that ran. Several exception table entries can share a handler.
static void write_handlers(outputStream* out, Method* m, MethodData* mdo) {
  if (!ProfileExceptionHandlers) {
    return;
  }
  ExceptionTable table(m);
  for (int i = 0; i < table.length(); i++) {
    int bci = table.handler_pc(i);
    bool written = false;
    for (int j = 0; j < i && !written; j++) {
      written = table.handler_pc(j) == bci;
    }
    if (written) {
      continue;
    }
    BitData* handler = mdo->exception_handler_bci_to_data_or_null(bci);
    if (handler != nullptr && handler->exception_handler_entered()) {
      out->print_cr("    @%d handler entered", bci);
    }
  }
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
        out->print_cr("    @%d branch always", pd->bci());
      } else if (taken == 0) {
        out->print_cr("    @%d branch never", pd->bci());
      } else {
        int percent = clamp((int)((100 * taken + (taken + not_taken) / 2) / (taken + not_taken)), 1, 99);
        out->print_cr("    @%d branch mixed %d%%", pd->bci(), percent);
      }
    } else if (pd->is_MultiBranchData()) {
      write_switch(out, pd->as_MultiBranchData());
    } else if (pd->is_BitData()) {
      if (pd->as_BitData()->null_seen()) {
        out->print_cr("    @%d %s null_seen", pd->bci(), kind_name(pd));
      }
      if (pd->is_ReceiverTypeData()) {
        write_classes(out, mdo, pd->as_ReceiverTypeData());
      } else if (pd->is_CounterData() && pd->as_CounterData()->count() > 0) {
        out->print_cr("    @%d %s reached %s", pd->bci(), kind_name(pd),
                      call_level(mdo, pd->as_CounterData()->count()));
      }
    }
  }
  write_handlers(out, m, mdo);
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
  }
  return mdo;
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

// Marks the cases of sd named by the rest of the line as run; false, with sd unchanged, if one does not exist.
static bool apply_switch(MultiBranchData* sd, Tokens* t, int n) {
  GrowableArray<int> hit;  // case indexes, with -1 for default
  for (const char* c = t->next(); c != nullptr; c = t->next()) {
    int index = -1;
    if (strcmp(c, "default") != 0) {
      if (c[0] < '0' || c[0] > '9') {
        return false;
      }
      index = atoi(c);
      if (index < 0 || index >= sd->number_of_cases()) {
        return false;
      }
    }
    hit.append(index);
  }
  if (hit.is_empty()) {
    return false;
  }
  uint count = (uint)MAX2(n / hit.length(), 1);
  for (int i = 0; i < hit.length(); i++) {
    if (hit.at(i) == -1) {
      sd->set_default_count(count);
    } else {
      sd->set_count_at(hit.at(i), count);
    }
  }
  return true;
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

// Applies an "@<bci> <kind> <fact>..." line to mdo, with n runs per bytecode, or fewer for a call that ran
// less often; false if it does not fit mdo.
static bool apply_fact(MethodData* mdo, int bci, const char* kind, Tokens* t, int n, TRAPS) {
  const char* fact = t->next();
  if (fact == nullptr) {
    return false;
  }
  int runs = n;
  if ((strcmp(kind, "call") == 0 || strcmp(kind, "virtual_call") == 0) && strcmp(fact, "null_seen") != 0) {
    runs = runs_for_level(t->next(), n);
    if (runs == 0) {
      return false;
    }
  }
  GrowableArray<Klass*> classes;
  bool all_loaded = true;
  if (strcmp(fact, "classes") == 0) {
    // Load the classes before taking the lock: loading can run Java code and reach a safepoint.
    for (const char* name = t->next(); name != nullptr; name = t->next()) {
      Klass* k = load_klass(name, THREAD);
      if (k != nullptr) {
        classes.append(k);
      } else {
        all_loaded = false;
      }
    }
    if (classes.is_empty() && all_loaded) {
      return false;  // no class on the line
    }
  }
  MutexLocker ml(mdo->extra_data_lock(), Mutex::_no_safepoint_check_flag);
  if (strcmp(kind, "handler") == 0) {
    // Handlers have entries of their own, apart from the one of the bytecode at the same bci.
    BitData* handler = ProfileExceptionHandlers ? mdo->exception_handler_bci_to_data_or_null(bci) : nullptr;
    if (handler == nullptr || strcmp(fact, "entered") != 0) {
      return false;
    }
    handler->set_exception_handler_entered();
    return true;
  }
  ProfileData* pd = mdo->bci_to_data(bci);
  if (pd == nullptr) {
    return false;
  }
  if (strcmp(kind, "branch") == 0 && pd->is_BranchData()) {
    const char* percent = t->next();
    int p;
    if (strcmp(fact, "always") == 0) {
      p = 100;
    } else if (strcmp(fact, "never") == 0) {
      p = 0;
    } else if (strcmp(fact, "mixed") == 0) {
      p = clamp(percent != nullptr ? atoi(percent) : 50, 1, 99);
    } else {
      return false;
    }
    uint taken = (uint)((jlong)n * p / 100);
    pd->as_BranchData()->set_taken(taken);
    pd->as_BranchData()->set_not_taken((uint)n - taken);
    return true;
  }
  if (strcmp(fact, "null_seen") == 0 && pd->is_BitData()) {
    pd->as_BitData()->set_null_seen();
    return true;
  }
  if (strcmp(kind, "switch") == 0 && strcmp(fact, "hit") == 0 && pd->is_MultiBranchData()) {
    return apply_switch(pd->as_MultiBranchData(), t, n);
  }
  if (pd->is_ReceiverTypeData()) {
    ReceiverTypeData* rd = pd->as_ReceiverTypeData();
    if (strcmp(fact, "polymorphic") == 0) {
      set_polymorphic(rd, runs);
      return true;
    }
    if (strcmp(fact, "classes") == 0) {
      if (!all_loaded || (uint)classes.length() > rd->row_limit()) {
        // Some class is missing here. Still record that the site ran, or C2 takes it as never reached.
        set_polymorphic(rd, runs);
        return false;
      }
      set_classes(rd, &classes, runs);
      return true;
    }
    return false;
  }
  if (strcmp(fact, "reached") == 0 && pd->is_CounterData()) {
    pd->as_CounterData()->set_count(runs);
    return true;
  }
  return false;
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
  // In a mature one, C2 takes a call, handler or switch case without a count as never reached.
  const int n = MAX2((int)(Tier4InvocationThreshold * ProfileMaturityPercentage / 100), 100);
  inputStream in(&input);
  Method* method = nullptr;  // the method of the last method line, or null if it was not found
  MethodData* mdo = nullptr;
  int methods = 0, missing_methods = 0, facts = 0, missing_facts = 0;
  for (; !in.done(); in.next()) {
    ResourceMark rm(THREAD);
    char* line = in.current_line();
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
