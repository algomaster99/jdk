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

// A method listed in the profile. The methods of one class form a list.
class PortableProfileEntry : public CHeapObj<mtCompiler> {
 public:
  Symbol* const _name;
  Symbol* const _signature;
  const int _tier;
  PortableProfileEntry* const _next;

  PortableProfileEntry(Symbol* name, Symbol* signature, int tier, PortableProfileEntry* next)
    : _name(name), _signature(signature), _tier(tier), _next(next) {}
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
    // <class>.<name><signature> tier=<1-4>; anything else is skipped
    char* dot = strchr(line, '.');
    char* paren = strchr(line, '(');
    char* space = strchr(line, ' ');
    int tier;
    if (line[0] == '#' || dot == nullptr || paren == nullptr || space == nullptr ||
        dot > paren || paren > space || sscanf(space, " tier=%d", &tier) != 1 ||
        tier < CompLevel_simple || tier > CompLevel_full_optimization) {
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
    CompLevel level = start_level(e->_tier);
    if (mh->highest_comp_level() >= level || !CompilationPolicy::can_be_compiled(mh, level) ||
        CompileBroker::compilation_is_in_queue(mh)) {
      continue;
    }
    if (log_is_enabled(Debug, jit, compilation)) {
      ResourceMark rm(THREAD);
      log_debug(jit, compilation)("PortableProfile: %s at tier %d", mh->name_and_sig_as_C_string(), (int)level);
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
  out.print_cr("# portable profile v1");
  for (int i = 0; i < _compiled->length(); i++) {
    Method* m = _compiled->at(i);
    out.print_cr("%s.%s%s tier=%d", m->method_holder()->name()->as_C_string(),
                 m->name()->as_C_string(), m->signature()->as_C_string(), m->highest_comp_level());
  }
  _compiled = nullptr;
}
