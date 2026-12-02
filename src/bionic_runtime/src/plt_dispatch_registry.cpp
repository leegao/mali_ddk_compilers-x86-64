#include "plt_dispatch_registry.hpp"
#include "mali_bionic_runtime_abi.h"
#include "runtime_config.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

extern char **environ;

extern "C" {

__attribute__((visibility("default")))
MaliAotPltFn g_aot_plt_table[MALI_AOT_MAX_PLT_SLOTS] = {};

__attribute__((visibility("default")))
uint64_t __mali_unhandled_plt_stub(AOTCPUState * /*cpu*/) {
    return 0;
}

__attribute__((visibility("default")))
bool aot_patch_plt_by_name(const char *sym_name, MaliAotPltFn fn) {
    if (!sym_name || !fn) return false;
    int64_t idx = mali_bionic::PltDispatchRegistry::global().lookupPltIndex(sym_name);
    if (idx < 0 || static_cast<size_t>(idx) >= MALI_AOT_MAX_PLT_SLOTS) return false;
    g_aot_plt_table[idx] = fn;
    return true;
}

} // extern "C"

namespace mali_bionic {

namespace {

uint64_t g_host_stack_chk_guard = 0x544c5343414e4152ULL;
const char *g_guest_progname = "mali_guest";
const char *g_aidl_allocator_desc = "android.hardware.graphics.allocator.IAllocator";

template <size_t Idx>
void defaultPltTrampoline(AOTCPUState *cpu) {
    PltDispatchRegistry::global().dispatchSlotDefault(Idx, cpu);
}

template <size_t... Is>
void installDefaultTrampolinesImpl(std::index_sequence<Is...>) {
    ((g_aot_plt_table[Is] = &defaultPltTrampoline<Is>), ...);
}

} // namespace

PltDispatchRegistry &PltDispatchRegistry::global() {
    static PltDispatchRegistry *s_instance = new PltDispatchRegistry();
    return *s_instance;
}

void PltDispatchRegistry::installDefaultTrampolines() {
    installDefaultTrampolinesImpl(std::make_index_sequence<MALI_AOT_MAX_PLT_SLOTS>{});
}

size_t PltDispatchRegistry::bindSlotNames(const char *const *names, size_t count) {
    index_by_name_.clear();
    const size_t limit = (count < MALI_AOT_MAX_PLT_SLOTS) ? count : MALI_AOT_MAX_PLT_SLOTS;
    size_t bound = 0;
    for (size_t i = 0; i < limit; ++i) {
        if (names && names[i] && names[i][0]) {
            slot_names_[i] = names[i];
            index_by_name_[slot_names_[i]] = static_cast<uint64_t>(i);
            bound++;
        } else {
            slot_names_[i].clear();
        }
    }
    for (size_t i = limit; i < MALI_AOT_MAX_PLT_SLOTS; ++i) {
        slot_names_[i].clear();
    }
    slot_count_ = limit;
    return bound;
}

void PltDispatchRegistry::registerLibcppExport(const char *sym, uint64_t rva, MaliAotPltFn fn, bool is_func) {
    if (!sym || !sym[0]) return;
    std::string s(sym);
    if (is_func && fn) {
        libcpp_funcs_[s] = fn;
        libcpp_func_rvas_[s] = rva;
    } else {
        libcpp_data_rvas_[s] = rva;
    }
    const size_t pos = s.find("St6__ndk1");
    if (pos != std::string::npos) {
        std::string alias = s;
        alias.replace(pos, 9, "St3__1");
        if (is_func && fn) {
            libcpp_funcs_[alias] = fn;
            libcpp_func_rvas_[alias] = rva;
        } else {
            libcpp_data_rvas_[alias] = rva;
        }
    }
}

void PltDispatchRegistry::clearLibcppExports() {
    libcpp_funcs_.clear();
    libcpp_func_rvas_.clear();
    libcpp_data_rvas_.clear();
}

MaliAotPltFn PltDispatchRegistry::lookupLibcppFunc(const std::string &sym) const {
    auto it = libcpp_funcs_.find(sym);
    return (it != libcpp_funcs_.end()) ? it->second : nullptr;
}

uint64_t PltDispatchRegistry::lookupLibcppFuncRva(const std::string &sym) const {
    auto it = libcpp_func_rvas_.find(sym);
    return (it != libcpp_func_rvas_.end()) ? it->second : 0ULL;
}

uint64_t PltDispatchRegistry::lookupLibcppDataRva(const std::string &sym) const {
    auto it = libcpp_data_rvas_.find(sym);
    return (it != libcpp_data_rvas_.end()) ? it->second : 0ULL;
}

int64_t PltDispatchRegistry::lookupPltIndex(const std::string &sym) const {
    auto it = index_by_name_.find(sym);
    return (it != index_by_name_.end()) ? static_cast<int64_t>(it->second) : -1;
}

const std::string &PltDispatchRegistry::slotName(size_t slot) const {
    static const std::string kEmpty;
    return (slot < MALI_AOT_MAX_PLT_SLOTS) ? slot_names_[slot] : kEmpty;
}

bool PltDispatchRegistry::tryDispatchSynthPltVa(AOTCPUState *cpu, uint64_t target_va) const {
    const size_t limit = slot_count_ ? slot_count_ : MALI_AOT_MAX_PLT_SLOTS;
    if (target_va >= kSynthPltVaBase &&
        target_va < kSynthPltVaBase + static_cast<uint64_t>(limit) * 4ULL &&
        ((target_va - kSynthPltVaBase) & 3ULL) == 0ULL) {
        const size_t idx = static_cast<size_t>((target_va - kSynthPltVaBase) / 4ULL);
        if (g_aot_plt_table[idx]) {
            g_aot_plt_table[idx](cpu);
            return true;
        }
    }
    return false;
}

void *PltDispatchRegistry::resolveHostGlobDatSymbol(const std::string &sym) {
    if (sym == "__stack_chk_guard") return &g_host_stack_chk_guard;
    if (sym == "__progname") return &g_guest_progname;
    if (sym == "_ZN4aidl7android8hardware8graphics9allocator10IAllocator10descriptorE") {
        return &g_aidl_allocator_desc;
    }
    if (sym == "stdin") return &stdin;
    if (sym == "stdout") return &stdout;
    if (sym == "stderr") return &stderr;
    if (sym == "environ") return &environ;
    return nullptr;
}

void PltDispatchRegistry::reportUnhandledPlt(const char *tag, size_t idx, const std::string &sym, AOTCPUState *cpu) {
    unhandled_hits_.fetch_add(1, std::memory_order_relaxed);
    const RuntimeConfig rcfg = RuntimeConfig::fromEnvironment();
    bool first = false;
    if (rcfg.stub_trace || rcfg.trap_unhandled_plt) {
        std::lock_guard<std::mutex> lk(log_mu_);
        std::string key = std::string(tag ? tag : "plt") + ":" +
                          (sym.empty() ? ("slot_" + std::to_string(idx)) : sym);
        first = unhandled_logged_.insert(key).second;
    }
    if ((rcfg.stub_trace && first) || rcfg.trap_unhandled_plt) {
        std::fprintf(stderr,
                     "[%s] unhandled slot=%zu sym='%s' x0=0x%" PRIx64 " lr=0x%" PRIx64 "\n",
                     tag ? tag : "plt", idx, sym.empty() ? "<unnamed>" : sym.c_str(),
                     cpu ? cpu->x[0] : 0ULL, cpu ? cpu->x[30] : 0ULL);
    }
    if (rcfg.trap_unhandled_plt) {
        std::abort();
    }
    if (cpu) cpu->x[0] = 0;
}

void PltDispatchRegistry::dispatchSlotDefault(size_t idx, AOTCPUState *cpu) {
    const std::string &sym = slotName(idx);
    if (!sym.empty()) {
        if (mali_bionic_dispatch_plt_symbol(sym.c_str(), cpu)) return;
        if (MaliAotPltFn fn = lookupLibcppFunc(sym)) {
            fn(cpu);
            return;
        }
        if (mali_bionic_dispatch_libcxx_sync_plt(sym.c_str(), cpu)) {
            return;
        }
    }
    reportUnhandledPlt("mali_plt", idx, sym, cpu);
}

} // namespace mali_bionic
