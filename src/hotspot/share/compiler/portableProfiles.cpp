#include "classfile/classLoaderData.hpp"
#include "classfile/classLoaderDataGraph.hpp"
#include "classfile/symbolTable.hpp"
#include "classfile/systemDictionary.hpp"
#include "compiler/compilationPolicy.hpp"
#include "compiler/compileBroker.hpp"
#include "compiler/compilerDefinitions.inline.hpp"
#include "compiler/portableProfiles.hpp"
#include "logging/log.hpp"
#include "memory/iterator.hpp"
#include "memory/resourceArea.hpp"
#include "oops/instanceKlass.hpp"
#include "oops/method.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/handles.inline.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/ostream.hpp"
#include "utilities/resourceHash.hpp"

// The key=value fields after a method's signature. To add a field, add a
// member here, a case in apply_field() and a print in write(). Readers skip
// keys they don't know, so older JDKs still read newer profiles.
struct PortableProfileFields {
  int tier = 0;         // highest tier compiled at; the only required field
  int invocations = 0;  // see the counter caveat in portableProfiles.hpp
  int backedges = 0;    // backward branches taken, roughly loop iterations
  int decompiles = 0;   // times compiled code for this method was deoptimized
};

static void apply_field(const char* key, int value, PortableProfileFields* f) {
  if      (strcmp(key, "tier") == 0)        f->tier = value;
  else if (strcmp(key, "invocations") == 0) f->invocations = value;
  else if (strcmp(key, "backedges") == 0)   f->backedges = value;
  else if (strcmp(key, "decompiles") == 0)  f->decompiles = value;
}

static bool is_blank(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Reads the blank-separated key=value tokens in p. A token that is not
// <lowercase key>=<int> is skipped. Returns false without a valid tier.
static bool parse_fields(const char* p, PortableProfileFields* f) {
  char key[32];
  int value;
  while (true) {
    while (*p != '\0' && is_blank(*p)) p++;
    if (*p == '\0') break;
    if (sscanf(p, "%31[a-z_]=%d", key, &value) == 2) {
      apply_field(key, value, f);
    }
    while (*p != '\0' && !is_blank(*p)) p++;
  }
  return f->tier >= CompLevel_simple && f->tier <= CompLevel_full_optimization;
}

// A method listed in the profile. The methods of one class form a list.
class PortableProfileEntry : public CHeapObj<mtCompiler> {
 public:
  Symbol* const _name;
  Symbol* const _signature;
  const PortableProfileFields _fields;
  PortableProfileEntry* const _next;

  PortableProfileEntry(Symbol* name, Symbol* signature, const PortableProfileFields& fields,
                       PortableProfileEntry* next)
    : _name(name), _signature(signature), _fields(fields), _next(next) {}
};

// Class name -> its methods. Filled once at startup, read-only afterwards.
typedef ResourceHashtable<Symbol*, PortableProfileEntry*, 1009, AnyObj::C_HEAP, mtCompiler> PortableProfileTable;
static PortableProfileTable* volatile _table = nullptr;

// Collects the initialized classes the profile lists. Only classes of the
// built-in loaders, which are never unloaded, so the pointers stay valid
// after the walk releases its lock.
class PortableProfileInitializedClasses : public KlassClosure {
  PortableProfileTable* const _table;
  GrowableArray<InstanceKlass*>* const _found;
 public:
  PortableProfileInitializedClasses(PortableProfileTable* table, GrowableArray<InstanceKlass*>* found)
    : _table(table), _found(found) {}

  void do_klass(Klass* k) {
    if (k->is_instance_klass() && InstanceKlass::cast(k)->is_initialized() &&
        k->class_loader_data()->is_permanent_class_loader_data() &&
        _table->get(k->name()) != nullptr) {
      _found->append(InstanceKlass::cast(k));
    }
  }
};

void PortableProfiles::load(TRAPS) {
  if (PortableProfile == nullptr) {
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
    // <class>.<name><signature> tier=<1-4> [key=value ...]; anything else is skipped
    char* dot = strchr(line, '.');
    char* paren = strchr(line, '(');
    char* space = strchr(line, ' ');
    PortableProfileFields fields;
    if (line[0] == '#' || dot == nullptr || paren == nullptr || space == nullptr ||
        dot > paren || paren > space || !parse_fields(space, &fields)) {
      continue;
    }
    bool created;
    PortableProfileEntry** head =
      table->put_if_absent(SymbolTable::new_symbol(line, (int)(dot - line)), nullptr, &created);
    *head = new PortableProfileEntry(SymbolTable::new_symbol(dot + 1, (int)(paren - dot - 1)),
                                     SymbolTable::new_symbol(paren, (int)(space - paren)),
                                     fields, *head);
    count++;
  }
  fclose(file);
  Atomic::release_store(&_table, table);

  // Most of java.base was initialized before this point, while _table was
  // still null, so compile_listed_methods() skipped it. Catch those classes up.
  // A class that finishes initializing during the walk may be handled twice.
  // That is harmless: compile_listed_methods() skips compiled or queued methods.
  ResourceMark rm(THREAD);
  GrowableArray<InstanceKlass*> initialized;
  PortableProfileInitializedClasses closure(table, &initialized);
  {
    // The walk holds a lock and forbids safepoints, so compile afterwards.
    MutexLocker ml(THREAD, ClassLoaderDataGraph_lock);
    ClassLoaderDataGraph::loaded_classes_do_keepalive(&closure);
  }
  for (int i = 0; i < initialized.length(); i++) {
    compile_listed_methods(initialized.at(i), THREAD);
  }
  log_info(jit, compilation)("PortableProfile: %d methods from %s, %d listed classes already initialized",
                             count, PortableProfile, initialized.length());
}

// The start tier CompilationPolicy::trained_transition_from_none() picks for
// training data without a profile. C2 needs a profile, so tier 4 starts at 3.
static CompLevel start_level(int tier) {
  switch (tier) {
    case CompLevel_simple:            return CompLevel_simple;
    case CompLevel_full_optimization: return CompLevel_full_profile;
    default:                          return CompLevel_limited_profile;
  }
}

void PortableProfiles::compile_listed_methods(InstanceKlass* ik, TRAPS) {
  PortableProfileTable* table = Atomic::load_acquire(&_table);
  PortableProfileEntry** head = (table == nullptr) ? nullptr : table->get(ik->name());
  if (head == nullptr) {
    return;
  }
  for (PortableProfileEntry* e = *head; e != nullptr; e = e->_next) {
    Method* m = ik->find_method(e->_name, e->_signature);
    if (m == nullptr) {
      continue;
    }
    methodHandle mh(THREAD, m);
    const PortableProfileFields& f = e->_fields;
    CompLevel level = start_level(f.tier);
    if (mh->highest_comp_level() >= level || !CompilationPolicy::can_be_compiled(mh, level) ||
        CompileBroker::compilation_is_in_queue(mh)) {
      continue;
    }
    if (log_is_enabled(Debug, jit, compilation)) {
      ResourceMark rm(THREAD);
      log_debug(jit, compilation)("PortableProfile: %s at tier %d (invocations=%d backedges=%d decompiles=%d)",
                                  mh->name_and_sig_as_C_string(), (int)level,
                                  f.invocations, f.backedges, f.decompiles);
    }
    CompileBroker::compile_method(mh, InvocationEntryBci, level, 0, CompileTask::Reason_MustBeCompiled, THREAD);
    if (HAS_PENDING_EXCEPTION) {
      CLEAR_PENDING_EXCEPTION;
    }
  }
}

static GrowableArray<Method*>* _compiled = nullptr;

static void collect_compiled(Method* m) {
  if (m->highest_comp_level() > CompLevel_none && !m->is_native() && !m->method_holder()->is_hidden()) {
    _compiled->append(m);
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
  out.print_cr("# portable profile v2");
  for (int i = 0; i < _compiled->length(); i++) {
    Method* m = _compiled->at(i);
    MethodData* mdo = m->method_data();
    out.print_cr("%s.%s%s tier=%d invocations=%d backedges=%d decompiles=%u",
                 m->method_holder()->name()->as_C_string(),
                 m->name()->as_C_string(), m->signature()->as_C_string(), m->highest_comp_level(),
                 m->invocation_count(), m->backedge_count(),
                 (mdo == nullptr) ? 0u : mdo->decompile_count());
  }
  _compiled = nullptr;
}
