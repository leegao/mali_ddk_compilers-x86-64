#include "trace_classifier.hpp"

#include <atomic>

#include <cstring>
#include <regex>


namespace {
std::atomic<MaliTraceDebugSymbolLookupFn> g_debug_sym_lookup{nullptr};
std::atomic<MaliTraceDebugSymbolEnumFn> g_debug_sym_enum{nullptr};
std::atomic<size_t> g_debug_sym_approx_count{0};
} // namespace

namespace mali_bionic::trace {

namespace {

inline bool starts_with(const char* s, const char* prefix) {
    return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

inline bool contains(const char* s, const char* sub) {
    return std::strstr(s, sub) != nullptr;
}

inline uint32_t hash_rva(uint32_t rva) {
    // Shift out 2-byte AArch64 instruction alignment bits and avalanche via Murmur3 finalizer.
    uint32_t h = rva >> 2;
    h ^= h >> 16;
    h *= 0x85ebca6bU;
    h ^= h >> 13;
    h *= 0xc2b2ae35U;
    h ^= h >> 16;
    return h;
}

/// Strip leading return type (if any) before the qualified function identifier.
const char* skip_return_type(const char* name) {
    if (!name) return "";
    // Find the first '(' outside template brackets to bound the function name span.
    int angle = 0;
    const char* paren = nullptr;
    for (const char* p = name; *p; ++p) {
        if (*p == '<') ++angle;
        else if (*p == '>' && angle > 0) --angle;
        else if (*p == '(' && angle == 0) {
            // "(anonymous namespace)::" is part of the scope, not the parameter list.
            if (starts_with(p, "(anonymous namespace)")) {
                p += 20;
                continue;
            }
            paren = p;
            break;
        }
    }
    const char* end = paren ? paren : (name + std::strlen(name));
    // Walk backwards from end for the last space at angle-bracket depth 0.
    angle = 0;
    const char* last_space = nullptr;
    for (const char* p = name; p < end; ++p) {
        if (*p == '<') ++angle;
        else if (*p == '>' && angle > 0) --angle;
        else if (*p == ' ' && angle == 0) {
            // Do not split inside "(anonymous namespace)" or "operator ".
            if (p > name && *(p - 1) == 's' && p >= name + 10 &&
                std::strncmp(p - 10, "(anonymous", 10) == 0) {
                continue;
            }
            last_space = p;
        }
    }
    if (last_space && last_space + 1 < end) {
        // Avoid splitting "operator new" or "const" return modifiers if it leaves operator keyword.
        if (starts_with(last_space + 1, "operator")) {
            return last_space + 1;
        }
        return last_space + 1;
    }
    return name;
}

} // namespace

SymbolTier TraceClassifier::classify_symbol_name(const char* name) {
    if (!name || !name[0]) return SymbolTier::Noise;

    const char* core = skip_return_type(name);

    // Tier 3 (Noise): STL, LLVM containers/casts/ADT/support, mempool/list allocators, C runtime.
    if (starts_with(core, "std::__1::") || starts_with(name, "std::__1::") ||
        starts_with(name, "_ZNSt3__1") || starts_with(name, "_ZNKSt3__1") ||
        starts_with(core, "__cxa_") || starts_with(core, "_Unwind_") ||
        starts_with(core, "_essl_list_") || starts_with(core, "_essl_mempool_") ||
        starts_with(core, "mali_mempool_") || starts_with(core, "mcl_refcounted_") ||
        starts_with(core, "gfx::malloc") || starts_with(core, "gfx::free") ||
        starts_with(core, "gfx::calloc") || starts_with(core, "gfx::realloc") ||
        starts_with(core, "operator new") || starts_with(core, "operator delete") ||
        starts_with(core, "__emutls_") || starts_with(core, "__on_dlclose")) {
        return SymbolTier::Noise;
    }

    if (starts_with(core, "llvm::SmallVector") ||
        starts_with(core, "llvm::DenseMap") ||
        starts_with(core, "llvm::SmallDenseMap") ||
        starts_with(core, "llvm::SmallPtrSet") ||
        starts_with(core, "llvm::SmallSet") ||
        starts_with(core, "llvm::StringMap") ||
        starts_with(core, "llvm::StringRef") ||
        starts_with(core, "llvm::Twine") ||
        starts_with(core, "llvm::APInt") ||
        starts_with(core, "llvm::APFloat") ||
        starts_with(core, "llvm::APSInt") ||
        starts_with(core, "llvm::ArrayRef") ||
        starts_with(core, "llvm::MutableArrayRef") ||
        starts_with(core, "llvm::BitVector") ||
        starts_with(core, "llvm::SmallBitVector") ||
        starts_with(core, "llvm::SparseBitVector") ||
        starts_with(core, "llvm::iplist") ||
        starts_with(core, "llvm::simple_ilist") ||
        starts_with(core, "llvm::ilist_") ||
        starts_with(core, "llvm::BumpPtrAllocator") ||
        starts_with(core, "llvm::SpecificBumpPtrAllocator") ||
        starts_with(core, "llvm::raw_ostream") ||
        starts_with(core, "llvm::raw_svector_ostream") ||
        starts_with(core, "llvm::raw_string_ostream") ||
        starts_with(core, "llvm::isa") ||
        starts_with(core, "llvm::cast") ||
        starts_with(core, "llvm::dyn_cast") ||
        starts_with(core, "llvm::PatternMatch::") ||
        starts_with(core, "llvm::hashing::") ||
        starts_with(core, "llvm::detail::") ||
        starts_with(core, "llvm::cl::") ||
        starts_with(core, "llvm::sys::") ||
        starts_with(core, "llvm::MCRegister") ||
        starts_with(core, "llvm::MachineOperand::get") ||
        starts_with(core, "llvm::MachineOperand::is") ||
        starts_with(core, "llvm::MachineInstr::get") ||
        starts_with(core, "llvm::Value::get") ||
        starts_with(core, "llvm::Use::") ||
        starts_with(core, "llvm::User::") ||
        starts_with(core, "llvm::Type::get") ||
        starts_with(core, "llvm::ConstantInt::get") ||
        starts_with(core, "llvm::MDNode::") ||
        starts_with(core, "llvm::DebugLoc::") ||
        starts_with(core, "llvm::yaml::")) {
        return SymbolTier::Noise;
    }

    // Tier 1 (DDK Compiler Semantic): SPIR2LIR, CMPBE LIR, LIR2LLVM, Mali/Valhall backend passes & helpers.
    if (starts_with(core, "spir2lir::") ||
        starts_with(core, "cmpbe_") ||
        starts_with(core, "cmpbep_") ||
        starts_with(core, "LIR2LLVMConverter::") ||
        starts_with(core, "TexIntrinsic::") ||
        starts_with(core, "llvm::Mali") ||
        starts_with(core, "llvm::Valhall") ||
        starts_with(core, "Valhall") ||
        starts_with(core, "Mali") ||
        starts_with(core, "NewFAUAllocation::") ||
        starts_with(core, "(anonymous namespace)::Valhall") ||
        starts_with(core, "(anonymous namespace)::Mali") ||
        starts_with(core, "(anonymous namespace)::TexCombiner") ||
        starts_with(core, "(anonymous namespace)::TexWriteMask") ||
        starts_with(core, "TexCombiner::") ||
        starts_with(core, "TexWriteMask::") ||
        contains(core, "Valhall") ||
        contains(core, "Mali") ||
        contains(core, "LIR2LLVM") ||
        contains(core, "spir2lir")) {
        return SymbolTier::DdkSemantic;
    }

    // Tier 2 (Core LLVM Passes & Codegen): SelectionDAG, DAGCombiner, NewPM passes, RegAlloc, Sched.
    if (starts_with(core, "llvm::SelectionDAG") ||
        starts_with(core, "llvm::DAGCombiner") ||
        starts_with(core, "(anonymous namespace)::DAGCombiner") ||
        starts_with(core, "llvm::TargetLowering") ||
        starts_with(core, "llvm::SLPVectorizer") ||
        starts_with(core, "llvm::GVNPass") ||
        starts_with(core, "llvm::EarlyCSE") ||
        starts_with(core, "llvm::InstCombiner") ||
        starts_with(core, "llvm::SROA") ||
        starts_with(core, "llvm::LoopUnroll") ||
        starts_with(core, "llvm::LoopVectorize") ||
        starts_with(core, "llvm::LICM") ||
        starts_with(core, "llvm::SimplifyCFG") ||
        starts_with(core, "llvm::DCEPass") ||
        starts_with(core, "llvm::ADCEPass") ||
        starts_with(core, "llvm::BDCEPass") ||
        starts_with(core, "llvm::MemCpyOpt") ||
        starts_with(core, "llvm::Reassociate") ||
        starts_with(core, "llvm::JumpThreading") ||
        starts_with(core, "llvm::CorrelatedValue") ||
        starts_with(core, "llvm::NewGVN") ||
        starts_with(core, "llvm::IPSCCP") ||
        starts_with(core, "llvm::SCCP") ||
        starts_with(core, "llvm::Inline") ||
        starts_with(core, "llvm::RAGreedy") ||
        starts_with(core, "llvm::RegAlloc") ||
        starts_with(core, "llvm::LiveIntervals") ||
        starts_with(core, "llvm::LiveRange") ||
        starts_with(core, "llvm::ScheduleDAG") ||
        starts_with(core, "llvm::MachineScheduler") ||
        starts_with(core, "llvm::MachineLICM") ||
        starts_with(core, "llvm::MachineCSE") ||
        starts_with(core, "llvm::MachineSink") ||
        starts_with(core, "llvm::MachinePipeliner") ||
        starts_with(core, "llvm::PeepholeOptimizer") ||
        starts_with(core, "llvm::TwoAddressInstruction") ||
        starts_with(core, "llvm::PHIElimination") ||
        starts_with(core, "llvm::RegisterCoalescer") ||
        starts_with(core, "llvm::VirtRegRewriter") ||
        starts_with(core, "llvm::PrologEpilogInserter") ||
        starts_with(core, "llvm::BranchFolder") ||
        starts_with(core, "llvm::PassManager") ||
        starts_with(core, "llvm::FunctionToLoopPassAdaptor") ||
        starts_with(core, "llvm::ModuleToFunctionPassAdaptor") ||
        starts_with(core, "llvm::FPPassManager") ||
        starts_with(core, "llvm::legacy::PassManager")) {
        return SymbolTier::LlvmCore;
    }

    // Remaining LLVM internals (mostly utility methods/accessors) are Tier 3 noise.
    if (starts_with(core, "llvm::") || starts_with(core, "clang::")) {
        return SymbolTier::Noise;
    }

    // Non-LLVM C/C++ compiler functions (LIR passes and internal helpers) are Tier 1 semantic.
    return SymbolTier::DdkSemantic;
}

CompilerLayer TraceClassifier::infer_layer_from_name(const char* name) {
    if (!name || !name[0]) return CompilerLayer::Unknown;
    const char* core = skip_return_type(name);

    if (starts_with(core, "spir2lir::") || contains(core, "spir2lir")) {
        return CompilerLayer::Spir2Lir;
    }
    if (starts_with(core, "LIR2LLVMConverter::") || contains(core, "LIR2LLVM") ||
        contains(core, "DummyModulePass") || starts_with(core, "TexIntrinsic::")) {
        return CompilerLayer::Lir2Llvm;
    }
    if (contains(core, "MBS2") || contains(core, "cmpbe_chunk_write") ||
        contains(core, "cmpbe_chunk_read")) {
        return CompilerLayer::Mbs2Emit;
    }
    if (contains(core, "Valhall") || starts_with(core, "TexCombiner::") ||
        starts_with(core, "TexWriteMask::") || starts_with(core, "NewFAUAllocation::") ||
        starts_with(core, "llvm::SelectionDAG") || starts_with(core, "llvm::DAGCombiner") ||
        starts_with(core, "llvm::RAGreedy") || starts_with(core, "llvm::RegAlloc") ||
        starts_with(core, "llvm::ScheduleDAG") || starts_with(core, "llvm::Machine")) {
        return CompilerLayer::ValhallMir;
    }
    if (starts_with(core, "llvm::") || contains(core, "Pass::run")) {
        return CompilerLayer::LlvmNewPm;
    }
    if (starts_with(core, "cmpbe_") || starts_with(core, "cmpbep_")) {
        return CompilerLayer::CmpbeLir;
    }
    return CompilerLayer::Unknown;
}

std::string TraceClassifier::shorten_symbol_name(const char* full_name, size_t max_len) {
    if (!full_name || !full_name[0]) return "<unknown>";
    const char* core = skip_return_type(full_name);

    // Copy up to parameter list '(' outside templates, collapsing template args when overly long.
    std::string out;
    out.reserve(64);
    int angle = 0;
    for (const char* p = core; *p; ++p) {
        if (starts_with(p, "(anonymous namespace)::")) {
            p += 22; // skip prefix cleanly
            continue;
        }
        if (*p == '<') {
            if (angle == 0) out.push_back('<');
            ++angle;
            continue;
        }
        if (*p == '>') {
            if (angle > 0) --angle;
            if (angle == 0) out.append("...>");
            continue;
        }
        if (angle > 0) continue;
        if (*p == '(') break;
        out.push_back(*p);
    }

    // Strip leading "llvm::" for readability in narrow columns.
    if (out.rfind("llvm::", 0) == 0 && out.size() > 6) {
        out.erase(0, 6);
    }
    if (out.empty()) out = full_name;
    if (max_len > 3 && out.size() > max_len) {
        out.resize(max_len - 3);
        out.append("...");
    }
    return out;
}

void TraceClassifier::insert_entry(uint32_t rva, uint8_t tier_and_layer, const char* name) {
    if (rva == 0 || table_.empty()) return;
    uint32_t idx = hash_rva(rva) & static_cast<uint32_t>(mask_);
    for (;;) {
        ClassifiedSymbol& slot = table_[idx];
        if (slot.rva == 0) {
            slot.rva = rva;
            slot.tier_and_layer = tier_and_layer;
            slot.full_name = name;
            ++count_;
            return;
        }
        if (slot.rva == rva) {
            // Keep higher-priority (numerically lower) tier if already present.
            if (static_cast<uint8_t>(unpack_tier(tier_and_layer)) <
                static_cast<uint8_t>(unpack_tier(slot.tier_and_layer))) {
                slot.tier_and_layer = tier_and_layer;
            }
            if (name && (!slot.full_name || !slot.full_name[0])) {
                slot.full_name = name;
            }
            return;
        }
        idx = (idx + 1U) & static_cast<uint32_t>(mask_);
    }
}

void TraceClassifier::initialize_from_symbols(const uint32_t* rvas,
                                              const char* const* names,
                                              size_t count,
                                              const std::vector<PassSlotMeta>& pass_catalog,
                                              const std::string& include_regex) {
    size_t min_cap = (count + pass_catalog.size() + 64) * 2;
    size_t cap = 1024;
    while (cap < min_cap) cap <<= 1;
    table_.assign(cap, ClassifiedSymbol{});
    mask_ = cap - 1;
    count_ = 0;

    bool use_regex = !include_regex.empty();
    std::regex re;
    if (use_regex) {
        try {
            re = std::regex(include_regex, std::regex::ECMAScript);
        } catch (const std::regex_error&) {
            use_regex = false;
        }
    }

    for (size_t i = 0; i < count; ++i) {
        uint32_t rva = rvas[i];
        const char* name = names[i];
        SymbolTier tier = classify_symbol_name(name);
        if (use_regex && tier == SymbolTier::Noise && name && std::regex_search(name, re)) {
            tier = SymbolTier::DdkSemantic;
        }
        CompilerLayer layer = infer_layer_from_name(name);
        insert_entry(rva, pack_tier_and_layer(tier, layer), name);
    }

    for (const auto& p : pass_catalog) {
        if (p.entry_rva != 0) {
            insert_entry(p.entry_rva,
                         pack_tier_and_layer(SymbolTier::PassBoundary, p.layer),
                         p.name);
        }
    }
}

void TraceClassifier::initialize(const std::vector<PassSlotMeta>& pass_catalog,
                                 const std::string& include_regex) {
    const size_t approx_syms = g_debug_sym_approx_count.load(std::memory_order_acquire);
    size_t min_cap = (approx_syms + pass_catalog.size() + 64) * 2;
    size_t cap = 1024;
    while (cap < min_cap) cap <<= 1;
    table_.assign(cap, ClassifiedSymbol{});
    mask_ = cap - 1;
    count_ = 0;

    bool use_regex = !include_regex.empty();
    std::regex re;
    if (use_regex) {
        try {
            re = std::regex(include_regex, std::regex::ECMAScript);
        } catch (const std::regex_error&) {
            use_regex = false;
        }
    }

    if (auto enum_fn = g_debug_sym_enum.load(std::memory_order_acquire)) {
        struct Ctx {
            TraceClassifier* self;
            bool use_regex;
            const std::regex* re;
        } ctx{this, use_regex, &re};
        enum_fn([](uint32_t rva, const char* name, void* user) {
            auto* c = static_cast<Ctx*>(user);
            SymbolTier tier = classify_symbol_name(name);
            if (c->use_regex && tier == SymbolTier::Noise && name && std::regex_search(name, *c->re)) {
                tier = SymbolTier::DdkSemantic;
            }
            CompilerLayer layer = infer_layer_from_name(name);
            c->self->insert_entry(rva, pack_tier_and_layer(tier, layer), name);
        }, &ctx);
    }

    // Promote registered Tier-0 pass entrypoints and top-level compile driver.
    for (const auto& p : pass_catalog) {
        if (p.entry_rva != 0) {
            insert_entry(p.entry_rva,
                         pack_tier_and_layer(SymbolTier::PassBoundary, p.layer),
                         p.name);
        }
    }
}

void TraceClassifier::register_synthetic_symbol(uint32_t rva, const char* name) {
    if (table_.empty() || !name) return;
    if (lookup(rva) != nullptr) return;
    insert_entry(rva, pack_tier_and_layer(SymbolTier::PassBoundary, CompilerLayer::Unknown), name);
}

const ClassifiedSymbol* TraceClassifier::lookup(uint32_t rva) const {
    if (rva == 0 || table_.empty()) return nullptr;
    uint32_t idx = hash_rva(rva) & static_cast<uint32_t>(mask_);
    for (;;) {
        const ClassifiedSymbol& slot = table_[idx];
        if (slot.rva == rva) return &slot;
        if (slot.rva == 0) return nullptr;
        idx = (idx + 1U) & static_cast<uint32_t>(mask_);
    }
}

uint8_t TraceClassifier::classify_rva_packed(uint32_t rva) const {
    const ClassifiedSymbol* sym = lookup(rva);
    if (sym) return sym->tier_and_layer;
    return pack_tier_and_layer(SymbolTier::DdkSemantic, CompilerLayer::Unknown);
}

} // namespace mali_bionic::trace

extern "C" void mali_trace_set_debug_symbol_provider(
    MaliTraceDebugSymbolLookupFn lookup_fn,
    MaliTraceDebugSymbolEnumFn enum_fn,
    size_t approx_count) {
    g_debug_sym_lookup.store(lookup_fn, std::memory_order_release);
    g_debug_sym_enum.store(enum_fn, std::memory_order_release);
    g_debug_sym_approx_count.store(approx_count, std::memory_order_release);
}

extern "C" const char* mali_trace_lookup_debug_symbol(uint64_t fn_va) {
    if (auto fn = g_debug_sym_lookup.load(std::memory_order_acquire)) {
        return fn(fn_va);
    }
    return nullptr;
}
