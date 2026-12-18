#include "cds/cdsConfig.hpp"
#include "classfile/symbolTable.hpp"
#include "classfile/systemDictionary.hpp"
#include "compiler/compilerDefinitions.inline.hpp"
#include "compiler/portableProfiles.hpp"
#include "logging/log.hpp"
#include "memory/resourceArea.hpp"
#include "oops/instanceKlass.hpp"
#include "oops/klass.inline.hpp"
#include "oops/method.inline.hpp"
#include "oops/methodData.hpp"
#include "oops/trainingData.hpp"
#include "runtime/atomic.hpp"
#include "runtime/deoptimization.hpp"
#include "runtime/handles.inline.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/istream.hpp"
#include "utilities/ostream.hpp"
#include "utilities/resourceHash.hpp"

static bool is_blank(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// The tier=<1-4> token in p; 0 without a valid tier.
static int parse_tier(const char* p) {
  int tier = 0;
  while (true) {
    while (*p != '\0' && is_blank(*p)) p++;
    if (*p == '\0') break;
    sscanf(p, "tier=%d", &tier);
    while (*p != '\0' && !is_blank(*p)) p++;
  }
  return (tier >= CompLevel_simple && tier <= CompLevel_full_optimization) ? tier : 0;
}

// A method listed in the profile.
class PortableProfileEntry : public CHeapObj<mtCompiler> {
 public:
  Symbol* const _name;
  Symbol* const _signature;
  const int _tier;  // highest tier compiled at
  PortableProfileEntry* const _next;
  volatile int _logged;  // set once tier_in_readable_profile() has logged this entry

  PortableProfileEntry(Symbol* name, Symbol* signature, int tier, PortableProfileEntry* next)
    : _name(name), _signature(signature), _tier(tier), _next(next), _logged(0) {}
};

// Class name -> its methods.
typedef ResourceHashtable<Symbol*, PortableProfileEntry*, 1009, AnyObj::C_HEAP, mtCompiler> PortableProfileTable;
static PortableProfileTable* volatile _table = nullptr;

void PortableProfiles::load(TRAPS) {
  if (PortableProfile == nullptr || CDSConfig::is_dumping_static_archive()) {
    return;
  }
  if (!CompilerConfig::is_tiered()) {
    warning("PortableProfile is ignored without tiered compilation");
    return;
  }
  FILE* file = os::fopen(PortableProfile, "r");
  if (file == nullptr) {
    warning("Cannot open PortableProfile %s", PortableProfile);
    return;
  }
  PortableProfileTable* table = new (mtCompiler) PortableProfileTable();
  int count = 0;
  char line[4096];
  while (fgets(line, sizeof(line), file) != nullptr) {
    // <class>.<name><signature> tier=<1-4>
    char* dot = strchr(line, '.');
    char* paren = strchr(line, '(');
    char* space = strchr(line, ' ');
    int tier = 0;
    if (line[0] == '#' || dot == nullptr || paren == nullptr || space == nullptr ||
        dot > paren || paren > space || (tier = parse_tier(space)) == 0) {
      continue;
    }
    bool created;
    PortableProfileEntry** head =
      table->put_if_absent(SymbolTable::new_symbol(line, (int)(dot - line)), nullptr, &created);
    *head = new PortableProfileEntry(SymbolTable::new_symbol(dot + 1, (int)(paren - dot - 1)),
                                     SymbolTable::new_symbol(paren, (int)(space - paren)),
                                     tier, *head);
    count++;
  }
  fclose(file);
  Atomic::release_store(&_table, table);
  log_info(jit, compilation)("PortableProfile: %d methods from %s", count, PortableProfile);
}

// The level to start a method profiled at tier, as trained_transition_from_none() does without an MDO.
static CompLevel level_for_tier(int tier) {
  switch (tier) {
    case CompLevel_simple:            return CompLevel_simple;
    case CompLevel_full_optimization: return CompLevel_full_profile;
    default:                          return CompLevel_limited_profile;
  }
}

// The profile entry for m, or null.
static PortableProfileEntry* find(const Method* m) {
  PortableProfileTable* table = Atomic::load_acquire(&_table);
  PortableProfileEntry** head = (table == nullptr) ? nullptr : table->get(m->method_holder()->name());
  for (PortableProfileEntry* e = (head == nullptr) ? nullptr : *head; e != nullptr; e = e->_next) {
    if (e->_name == m->name() && e->_signature == m->signature()) {
      return e;
    }
  }
  return nullptr;
}

bool PortableProfiles::is_listed(const Method* m) {
  return find(m) != nullptr;
}

CompLevel PortableProfiles::tier_in_readable_profile(const Method* m) {
  PortableProfileEntry* e = find(m);
  if (e == nullptr) {
    return CompLevel_none;
  }
  CompLevel level = level_for_tier(e->_tier);
  // Logs each entry once.
  if (log_is_enabled(Debug, jit, compilation) && Atomic::cmpxchg(&e->_logged, 0, 1) == 0) {
    ResourceMark rm;
    log_debug(jit, compilation)("PortableProfile: %s at tier %d", m->name_and_sig_as_C_string(), (int)level);
  }
  return level;
}

static GrowableArray<Method*>* _compiled = nullptr;

static void collect_compiled(Method* m) {
  if (m->highest_comp_level() > CompLevel_none && !m->is_native() && !m->method_holder()->is_hidden()) {
    _compiled->append(m);
  }
}

// Writes a profiled type: the class seen, "unknown" if several were seen, else "none"; "+null" if null was seen.
static void print_type(outputStream* out, intptr_t v) {
  Klass* k = TypeEntries::valid_klass(v);
  if (TypeEntries::is_type_unknown(v)) {
    out->print("unknown");
  } else if (k != nullptr && k->is_loader_present_and_alive()) {
    out->print("%s", k->name()->as_C_string());
  } else {
    out->print("none");
  }
  if (TypeEntries::was_null_seen(v)) {
    out->print("+null");
  }
}

// Writes the deoptimization recorded at a bytecode, if any, e.g. " trap=null_check+recompiled".
static void print_trap(outputStream* out, int trap_state) {
  int reason = Deoptimization::trap_state_reason(trap_state);
  if (reason != Deoptimization::Reason_none) {
    out->print(" trap=%s%s", Deoptimization::trap_reason_name(reason),
               Deoptimization::trap_state_is_recompiled(trap_state) ? "+recompiled" : "");
  }
}

// Writes the classes a call or type check saw, with how often each was seen.
static void print_receivers(outputStream* out, ReceiverTypeData* d) {
  for (uint row = 0; row < ReceiverTypeData::row_limit(); row++) {
    Klass* k = d->receiver(row);
    if (k != nullptr && k->is_loader_present_and_alive()) {
      out->print(" %s=%u", k->name()->as_C_string(), d->receiver_count(row));
    }
  }
}

// Writes the types passed to and returned by a call; slotN is the argument in stack slot N.
template <class T> static void print_call_types(outputStream* out, T* call) {
  if (call->has_arguments()) {
    for (int i = 0; i < call->number_of_arguments(); i++) {
      out->print(" slot%u=", call->args()->stack_slot(i));
      print_type(out, call->args()->type(i));
    }
  }
  if (call->has_return()) {
    out->print(" ret=");
    print_type(out, call->ret()->type());
  }
}

// Writes mdo after its method: a line of whole-method counters, then a line per profiled bytecode.
static void write_method_data(outputStream* out, MethodData* mdo) {
  ResourceMark rm;
  out->print("  mdo invocations=%d backedges=%d loops=%d blocks=%d would_profile=%d",
             mdo->invocation_count(), mdo->backedge_count(),
             mdo->num_loops(), mdo->num_blocks(), mdo->would_profile() ? 1 : 0);
  const char* sep = " traps=";
  for (int r = 0; r < Deoptimization::Reason_TRAP_HISTORY_LENGTH; r++) {
    if (mdo->trap_count(r) != 0) {
      out->print("%s%s:%d", sep, Deoptimization::trap_reason_name(r), (int)mdo->trap_count(r));
      sep = ",";
    }
  }
  out->cr();

  for (ProfileData* pd = mdo->first_data(); mdo->is_valid(pd); pd = mdo->next_data(pd)) {
    out->print("    @%d", pd->bci());
    switch (((DataLayout*)pd->dp())->tag()) {
    case DataLayout::bit_data_tag:  // flags only
      out->print(" bit");
      break;
    case DataLayout::counter_data_tag:  // invokestatic, invokespecial, invokedynamic: times run
      out->print(" counter count=%d", pd->as_CounterData()->count());
      break;
    case DataLayout::jump_data_tag:  // goto, jsr: times taken
      out->print(" jump taken=%u", pd->as_JumpData()->taken());
      break;
    case DataLayout::branch_data_tag:  // if*: times jumped and fell through
      out->print(" branch taken=%u not_taken=%u", pd->as_BranchData()->taken(), pd->as_BranchData()->not_taken());
      break;
    case DataLayout::multi_branch_data_tag: {  // tableswitch, lookupswitch: times each case ran
      MultiBranchData* d = pd->as_MultiBranchData();
      out->print(" switch default=%u", d->default_count());
      for (int i = 0; i < d->number_of_cases(); i++) {
        out->print(" case%d=%u", i, d->count_at(i));
      }
      break;
    }
    case DataLayout::receiver_type_data_tag:  // checkcast, instanceof, aastore: count = other classes
      out->print(" type_check count=%d", pd->as_CounterData()->count());
      print_receivers(out, pd->as_ReceiverTypeData());
      break;
    case DataLayout::virtual_call_data_tag:  // invokevirtual, invokeinterface: count = calls on other classes
      out->print(" virtual_call count=%d", pd->as_CounterData()->count());
      print_receivers(out, pd->as_ReceiverTypeData());
      break;
    case DataLayout::virtual_call_type_data_tag:
      out->print(" virtual_call count=%d", pd->as_CounterData()->count());
      print_receivers(out, pd->as_ReceiverTypeData());
      print_call_types(out, pd->as_VirtualCallTypeData());
      break;
    case DataLayout::call_type_data_tag:
      out->print(" call count=%d", pd->as_CounterData()->count());
      print_call_types(out, pd->as_CallTypeData());
      break;
    case DataLayout::ret_data_tag: {  // ret: times it returned to each bci
      RetData* d = pd->as_RetData();
      out->print(" ret count=%d", d->count());
      for (uint row = 0; row < RetData::row_limit(); row++) {
        if (d->bci(row) != RetData::no_bci) {
          out->print(" bci%d=%u", d->bci(row), d->bci_count(row));
        }
      }
      break;
    }
    default:
      out->print(" tag%d", ((DataLayout*)pd->dp())->tag());
    }
    if (pd->is_BitData() && pd->as_BitData()->null_seen()) {
      out->print(" null_seen");
    }
    print_trap(out, pd->trap_state());
    out->cr();
  }

  ParametersTypeData* parameters = mdo->parameters_type_data();
  if (parameters != nullptr) {
    out->print("    parameters");
    for (int i = 0; i < parameters->number_of_parameters(); i++) {
      out->print(" slot%u=", parameters->parameters()->stack_slot(i));
      print_type(out, parameters->parameters()->type(i));
    }
    out->cr();
  }

  // Deoptimizations at bytecodes without other profile data.
  stringStream traps;
  {
    MutexLocker ml(mdo->extra_data_lock(), Mutex::_no_safepoint_check_flag);
    for (DataLayout* dp = mdo->extra_data_base(); dp < mdo->args_data_limit(); dp = MethodData::next_extra(dp)) {
      if (dp->tag() == DataLayout::bit_data_tag) {
        traps.print("    @%d bit", dp->bci());
      } else if (dp->tag() == DataLayout::speculative_trap_data_tag) {
        Method* m = SpeculativeTrapData(dp).method();
        if (m == nullptr || !m->method_holder()->is_loader_present_and_alive()) {
          continue;
        }
        traps.print("    @%d speculative method=%s.%s%s", dp->bci(), m->method_holder()->name()->as_C_string(),
                    m->name()->as_C_string(), m->signature()->as_C_string());
      } else {
        break;
      }
      print_trap(&traps, dp->trap_state());
      traps.cr();
    }
  }
  out->print_raw(traps.base(), traps.size());

  for (DataLayout* dp = mdo->exception_handler_data_base(); dp < mdo->exception_handler_data_limit();
       dp = MethodData::next_extra(dp)) {
    if (BitData(dp).exception_handler_entered()) {
      out->print_cr("    @%d handler_entered", dp->bci());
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
  _compiled = new GrowableArray<Method*>(1024);
  SystemDictionary::methods_do(collect_compiled); // collect first: methods_do holds a lock
  out.print_cr("# portable profile v3");
  for (int i = 0; i < _compiled->length(); i++) {
    Method* m = _compiled->at(i);
    MethodData* mdo = m->method_data();
    out.print_cr("%s.%s%s tier=%d", m->method_holder()->name()->as_C_string(),
                 m->name()->as_C_string(), m->signature()->as_C_string(), m->highest_comp_level());
    if (mdo != nullptr) {
      write_method_data(&out, mdo);
    }
  }
  _compiled = nullptr;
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
  // The rest of the line.
  char* rest() { return _p; }
};

static jlong number(const char* s) {
  return strtoll(s, nullptr, 10);
}

// The class named name (e.g. java/lang/String or [I), loaded through the app class loader, or null.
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

// The type cell for a written type: a class, "unknown" or "none", with "+null" if null was seen.
static intptr_t type_cell(char* v, TRAPS) {
  intptr_t cell = 0;
  size_t len = strlen(v);
  if (len > 5 && strcmp(v + len - 5, "+null") == 0) {
    cell = TypeEntries::null_seen;
    v[len - 5] = '\0';
  }
  if (strcmp(v, "none") == 0) {
    return cell;
  }
  Klass* k = (strcmp(v, "unknown") == 0) ? nullptr : load_klass(v, THREAD);
  return (k != nullptr) ? TypeEntries::with_status(k, cell) : (cell | TypeEntries::type_unknown);
}

// The deoptimization reason with this name, or Reason_none.
static int reason_named(const char* name) {
  for (int r = 0; r < Deoptimization::Reason_LIMIT; r++) {
    if (strcmp(Deoptimization::trap_reason_name(r), name) == 0) {
      return r;
    }
  }
  return (strcmp(name, "many") == 0) ? Deoptimization::Reason_many : Deoptimization::Reason_none;
}

// The trap state for a written trap, e.g. "null_check+recompiled", or 0 if it cannot be recorded.
static int trap_state(char* v) {
  char* plus = strchr(v, '+');
  bool recompiled = (plus != nullptr && strcmp(plus, "+recompiled") == 0);
  if (plus != nullptr) {
    *plus = '\0';
  }
  int reason = reason_named(v);
  if (reason != Deoptimization::Reason_many &&
      !Deoptimization::reason_is_recorded_per_bytecode((Deoptimization::DeoptReason)reason)) {
    return 0;
  }
  return Deoptimization::trap_state_set_recompiled(Deoptimization::trap_state_add_reason(0, reason), recompiled);
}

// Sets the cell at offset in entry pd.
static void set_cell(ProfileData* pd, ByteSize offset, intptr_t value) {
  *(intptr_t*)(pd->dp() + in_bytes(offset)) = value;
}

// Sets an argument type (key slotN) or the return type (key ret) of a call.
template <class T> static void set_call_type(T* call, const char* key, intptr_t cell) {
  if (strcmp(key, "ret") == 0) {
    if (call->has_return()) {
      set_cell(call, call->return_type_offset(), cell);
    }
  } else if (call->has_arguments()) {
    uint slot = (uint)number(key + strlen("slot"));
    for (int i = 0; i < call->number_of_arguments(); i++) {
      if (call->args()->stack_slot(i) == slot) {
        set_cell(call, call->argument_type_offset(i), cell);
      }
    }
  }
}

// Sets mdo's whole-method counters from the fields of an mdo line.
static void apply_counters(MethodData* mdo, Tokens* t) {
  for (char* token = t->next(); token != nullptr; token = t->next()) {
    char* eq = strchr(token, '=');
    if (eq == nullptr) {
      continue;
    }
    *eq = '\0';
    const char* v = eq + 1;
    if (strcmp(token, "invocations") == 0) {
      mdo->invocation_counter()->set((uint)number(v));
    } else if (strcmp(token, "backedges") == 0) {
      mdo->backedge_counter()->set((uint)number(v));
    } else if (strcmp(token, "loops") == 0) {
      mdo->set_num_loops((short)number(v));
    } else if (strcmp(token, "blocks") == 0) {
      mdo->set_num_blocks((short)number(v));
    } else if (strcmp(token, "would_profile") == 0) {
      mdo->set_would_profile(number(v) != 0);
    } else if (strcmp(token, "traps") == 0) {  // reason:count,...
      for (char* r = eq + 1; r != nullptr; ) {
        char* comma = strchr(r, ',');
        char* colon = strchr(r, ':');
        if (colon != nullptr && (comma == nullptr || colon < comma)) {
          *colon = '\0';
          int reason = reason_named(r);
          jlong n = number(colon + 1);  // -1: saturated
          jlong times = (reason > 0 && reason < Deoptimization::Reason_TRAP_HISTORY_LENGTH) ?
                        ((n < 0 || n > 255) ? 255 : n) : 0;
          for (jlong i = 0; i < times; i++) {
            mdo->inc_trap_count(reason);
          }
        }
        r = (comma != nullptr) ? comma + 1 : nullptr;
      }
    }
  }
}

// Whether key names a field of an entry line rather than a class seen by a call or type check.
static bool is_field(const char* key) {
  return strcmp(key, "count") == 0 || strcmp(key, "taken") == 0 || strcmp(key, "not_taken") == 0 ||
         strcmp(key, "default") == 0 || strcmp(key, "trap") == 0 || strcmp(key, "method") == 0 ||
         strcmp(key, "ret") == 0 || strncmp(key, "case", 4) == 0 || strncmp(key, "bci", 3) == 0 ||
         strncmp(key, "slot", 4) == 0;
}

// Fills mdo's entry at bci from the fields of an "@<bci> <kind> <field>..." line; false if mdo has no such entry.
static bool apply_entry(MethodData* mdo, int bci, const char* kind, Tokens* t, TRAPS) {
  if (strcmp(kind, "handler_entered") == 0) {
    BitData* handler = mdo->exception_handler_bci_to_data_or_null(bci);
    if (handler != nullptr) {
      handler->set_exception_handler_entered();
    }
    return handler != nullptr;
  }
  // Load every class first: class loading may safepoint, which extra_data_lock does not allow.
  GrowableArray<char*> keys;
  GrowableArray<char*> values;
  GrowableArray<intptr_t> cells;  // the class of a receiver, or the cell of a type
  Method* speculative = nullptr;
  for (char* token = t->next(); token != nullptr; token = t->next()) {
    char* eq = strchr(token, '=');
    char* value = nullptr;
    if (eq != nullptr) {
      *eq = '\0';
      value = eq + 1;
    }
    intptr_t cell = 0;
    if (value != nullptr && (strncmp(token, "slot", 4) == 0 || strcmp(token, "ret") == 0)) {
      cell = type_cell(value, THREAD);
    } else if (value != nullptr && strcmp(token, "method") == 0) {
      speculative = load_method(value, THREAD);
    } else if (value != nullptr && !is_field(token)) {
      cell = (intptr_t)load_klass(token, THREAD);
    }
    keys.append(token);
    values.append(value);
    cells.append(cell);
  }
  if (strcmp(kind, "speculative") == 0 && speculative == nullptr) {
    return false;
  }

  MutexLocker ml(mdo->extra_data_lock(), Mutex::_no_safepoint_check_flag);
  ProfileData* pd = (speculative != nullptr) ? mdo->allocate_bci_to_data(bci, speculative) : mdo->bci_to_data(bci);
  if (pd == nullptr && strcmp(kind, "bit") == 0) {
    pd = mdo->allocate_bci_to_data(bci, nullptr);  // a trap at a bytecode without other profile data
  }
  if (pd == nullptr) {
    return false;
  }
  uint row = 0;
  for (int i = 0; i < keys.length(); i++) {
    const char* key = keys.at(i);
    char* v = values.at(i);
    if (v == nullptr) {
      if (strcmp(key, "null_seen") == 0 && pd->is_BitData()) {
        pd->as_BitData()->set_null_seen();
      }
    } else if (strcmp(key, "count") == 0 && pd->is_CounterData()) {
      pd->as_CounterData()->set_count((int)number(v));
    } else if (strcmp(key, "taken") == 0 && pd->is_JumpData()) {
      pd->as_JumpData()->set_taken((uint)number(v));
    } else if (strcmp(key, "not_taken") == 0 && pd->is_BranchData()) {
      pd->as_BranchData()->set_not_taken((uint)number(v));
    } else if (strcmp(key, "default") == 0 && pd->is_MultiBranchData()) {
      set_cell(pd, MultiBranchData::default_count_offset(), (intptr_t)number(v));
    } else if (strncmp(key, "case", 4) == 0 && pd->is_MultiBranchData()) {
      int index = (int)number(key + 4);
      if (index < pd->as_MultiBranchData()->number_of_cases()) {
        set_cell(pd, MultiBranchData::case_count_offset(index), (intptr_t)number(v));
      }
    } else if (strcmp(key, "trap") == 0) {
      pd->set_trap_state(trap_state(v));
    } else if (strncmp(key, "slot", 4) == 0 || strcmp(key, "ret") == 0) {
      if (pd->is_VirtualCallTypeData()) {
        set_call_type(pd->as_VirtualCallTypeData(), key, cells.at(i));
      } else if (pd->is_CallTypeData()) {
        set_call_type(pd->as_CallTypeData(), key, cells.at(i));
      }
    } else if (cells.at(i) != 0 && pd->is_ReceiverTypeData()) {
      ReceiverTypeData* d = pd->as_ReceiverTypeData();
      if (row < ReceiverTypeData::row_limit()) {
        d->set_receiver(row, (Klass*)cells.at(i));
        d->set_receiver_count(row, (uint)number(v));
        row++;
      } else {
        d->set_count(d->count() + (int)number(v));  // more classes than rows: count them as other classes
      }
    }
  }
  return true;
}

// Sets the parameter types of mdo from the fields of a "parameters slotN=<type>..." line.
static void apply_parameters(MethodData* mdo, Tokens* t, TRAPS) {
  ParametersTypeData* parameters = mdo->parameters_type_data();
  for (char* token = t->next(); token != nullptr && parameters != nullptr; token = t->next()) {
    char* eq = strchr(token, '=');
    if (eq == nullptr || strncmp(token, "slot", 4) != 0) {
      continue;
    }
    *eq = '\0';
    uint slot = (uint)number(token + 4);
    intptr_t cell = type_cell(eq + 1, THREAD);
    for (int i = 0; i < parameters->number_of_parameters(); i++) {
      if (parameters->parameters()->stack_slot(i) == slot) {
        set_cell(parameters, ParametersTypeData::type_offset(i), cell);
      }
    }
  }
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
  inputStream in(&input);
  Method* method = nullptr;  // the method of the last method line, or null if it was not found
  MethodData* mdo = nullptr;
  int methods = 0, missing_methods = 0, entries = 0, missing_entries = 0;
  for (; !in.done(); in.next()) {
    ResourceMark rm(THREAD);
    char* line = in.current_line();
    Tokens t(line);
    char* first = t.next();
    if (first == nullptr || first[0] == '#') {
      continue;
    }
    if (!is_blank(line[0])) {  // <class>.<name><signature> tier=<1-4>
      int tier = parse_tier(t.rest());
      method = (tier != 0) ? load_method(first, THREAD) : nullptr;
      mdo = nullptr;
      MethodTrainingData* mtd = nullptr;
      if (method != nullptr) {
        methodHandle mh(THREAD, method);
        mtd = MethodTrainingData::make(mh);
      }
      if (mtd == nullptr) {
        method = nullptr;
        missing_methods++;
        continue;
      }
      mtd->notice_compilation(tier);
      mtd->notice_toplevel_compilation(tier);
      methods++;
    } else if (method == nullptr) {
      continue;
    } else if (strcmp(first, "mdo") == 0) {
      methodHandle mh(THREAD, method);
      if (mh->method_data() == nullptr) {
        Method::build_profiling_method_data(mh, THREAD);
        if (HAS_PENDING_EXCEPTION) {
          CLEAR_PENDING_EXCEPTION;
        }
      }
      mdo = mh->method_data();
      if (mdo != nullptr) {
        apply_counters(mdo, &t);
      }
    } else if (mdo != nullptr && first[0] == '@') {
      char* kind = t.next();
      if (kind != nullptr && apply_entry(mdo, (int)number(first + 1), kind, &t, THREAD)) {
        entries++;
      } else {
        missing_entries++;
      }
    } else if (mdo != nullptr && strcmp(first, "parameters") == 0) {
      apply_parameters(mdo, &t, THREAD);
    }
  }
  log_info(aot)("PortableProfile: training data for %d methods (%d not found), %d MethodData entries "
                "(%d not found) from %s", methods, missing_methods, entries, missing_entries, PortableProfile);
}
