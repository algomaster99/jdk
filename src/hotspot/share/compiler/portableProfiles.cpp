#include "classfile/symbolTable.hpp"
#include "classfile/systemDictionary.hpp"
#include "compiler/compiler_globals.hpp"
#include "compiler/portableProfiles.hpp"
#include "logging/log.hpp"
#include "memory/resourceArea.hpp"
#include "oops/instanceKlass.hpp"
#include "oops/method.inline.hpp"
#include "oops/methodData.hpp"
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

// The name written for the kind of entry pd, e.g. "type_check" for checkcast and instanceof.
static const char* kind_name(ProfileData* pd) {
  if (pd->is_VirtualCallData()) return "virtual_call";
  if (pd->is_ReceiverTypeData()) return "type_check";
  if (pd->is_CounterData()) return "counter";
  return "bit";
}

// Writes m's line and the branch directions and null_seen sites in its MethodData.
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
        continue;  // never reached
      } else if (not_taken == 0) {
        out->print_cr("    @%d branch always", pd->bci());
      } else if (taken == 0) {
        out->print_cr("    @%d branch never", pd->bci());
      } else {
        int percent = clamp((int)((100 * taken + (taken + not_taken) / 2) / (taken + not_taken)), 1, 99);
        out->print_cr("    @%d branch mixed %d%%", pd->bci(), percent);
      }
    } else if (pd->is_BitData() && pd->as_BitData()->null_seen()) {
      out->print_cr("    @%d %s null_seen", pd->bci(), kind_name(pd));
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

// Applies an "@<bci> <kind> <fact>..." line to mdo, with n runs per branch; false if it does not fit mdo.
static bool apply_fact(MethodData* mdo, int bci, const char* kind, Tokens* t, int n) {
  const char* fact = t->next();
  const char* percent = t->next();
  if (fact == nullptr) {
    return false;
  }
  MutexLocker ml(mdo->extra_data_lock(), Mutex::_no_safepoint_check_flag);
  ProfileData* pd = mdo->bci_to_data(bci);
  if (pd == nullptr) {
    return false;
  }
  if (strcmp(kind, "branch") == 0 && pd->is_BranchData()) {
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
  // Invocations per method and runs per branch: the fewest this JDK's policy treats as a mature profile.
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
    if (mdo != nullptr && kind != nullptr && apply_fact(mdo, atoi(first + 1), kind, &t, n)) {
      facts++;
    } else {
      missing_facts++;
    }
  }
  log_info(aot)("PortableProfile: %d methods (%d not found), %d facts (%d not applied), %d runs per branch, from %s",
                methods, missing_methods, facts, missing_facts, n, PortableProfile);
}
