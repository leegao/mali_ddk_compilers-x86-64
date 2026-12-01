#pragma once

#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "aot_cpu_state.h"

namespace mali_bionic {

/**
 * Classifies how a Bionic PLT stub lowers/executes on x86-64 without repeating
 * boilerplate per symbol.
 */
enum class StubKind : uint8_t {
    NoOp = 0,       ///< Leaves guest register state unchanged.
    ConstZero = 1,  ///< Sets `cpu->x[0] = 0`.
    ConstVal = 2,   ///< Sets `cpu->x[0] = const_val`.
    ReturnArg = 3,  ///< Sets `cpu->x[0] = cpu->x[arg_index]` (e.g. self/arg0).
    Custom = 4,     ///< Invokes registered `custom_fn(cpu)` handler.
};

using CustomStubFn = void (*)(AOTCPUState *cpu);

/** Declarative specification for one Bionic runtime stub entry. */
struct StubSpec {
    std::string symbol;
    StubKind kind = StubKind::ConstZero;
    int64_t const_val = 0;
    uint8_t arg_index = 0;
    CustomStubFn custom_fn = nullptr;
    std::string note;
};

namespace stub_dsl {

inline StubSpec noop(std::string sym, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::NoOp, 0, 0, nullptr, std::move(note)};
}

inline StubSpec const_zero(std::string sym, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::ConstZero, 0, 0, nullptr, std::move(note)};
}

inline StubSpec const_val(std::string sym, int64_t value, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::ConstVal, value, 0, nullptr, std::move(note)};
}

template <int64_t Value>
inline StubSpec const_c(std::string sym, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::ConstVal, Value, 0, nullptr, std::move(note)};
}

template <uint8_t ArgIdx>
inline StubSpec return_arg(std::string sym, std::string note = "") {
    static_assert(ArgIdx < 8, "AAPCS64 integer argument index must be in [0, 7]");
    return StubSpec{std::move(sym), StubKind::ReturnArg, 0, ArgIdx, nullptr, std::move(note)};
}

inline StubSpec custom(std::string sym, CustomStubFn fn, std::string note = "") {
    return StubSpec{std::move(sym), StubKind::Custom, 0, 0, fn, std::move(note)};
}

} // namespace stub_dsl

/**
 * Thread-safe registry that dispatches Bionic PLT symbols according to
 * declarative `StubSpec` rules and tracks per-symbol invocation counts.
 */
class BionicStubRegistry {
public:
    BionicStubRegistry() = default;

    void registerStub(StubSpec spec) {
        std::lock_guard<std::mutex> lk(mu_);
        std::string key = spec.symbol;
        auto it = entries_.find(key);
        if (it != entries_.end()) {
            it->second->spec = std::move(spec);
        } else {
            auto entry = std::make_unique<Entry>();
            entry->spec = std::move(spec);
            entries_.emplace(std::move(key), std::move(entry));
        }
    }

    void registerTable(std::initializer_list<StubSpec> specs) {
        for (const auto &s : specs) {
            registerStub(s);
        }
    }

    bool dispatch(const std::string &sym, AOTCPUState *cpu) const {
        const Entry *entry = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = entries_.find(sym);
            if (it == entries_.end()) return false;
            entry = it->second.get();
        }
        entry->hits.fetch_add(1, std::memory_order_relaxed);
        if (!cpu) return true;
        switch (entry->spec.kind) {
            case StubKind::NoOp:
                break;
            case StubKind::ConstZero:
                cpu->x[0] = 0;
                break;
            case StubKind::ConstVal:
                cpu->x[0] = static_cast<uint64_t>(entry->spec.const_val);
                break;
            case StubKind::ReturnArg:
                cpu->x[0] = cpu->x[entry->spec.arg_index & 7U];
                break;
            case StubKind::Custom:
                if (entry->spec.custom_fn) {
                    entry->spec.custom_fn(cpu);
                } else {
                    cpu->x[0] = 0;
                }
                break;
        }
        return true;
    }

    const StubSpec *find(const std::string &sym) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(sym);
        return (it != entries_.end()) ? &it->second->spec : nullptr;
    }

    uint64_t hitCount(const std::string &sym) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(sym);
        return (it != entries_.end()) ? it->second->hits.load(std::memory_order_relaxed) : 0;
    }

    size_t countByKind(StubKind kind) const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto &kv : entries_) {
            if (kv.second->spec.kind == kind) ++n;
        }
        return n;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return entries_.size();
    }

    /** Returns the process-wide default Bionic stub registry populated by `src/bionic_runtime/`. */
    static BionicStubRegistry &defaultRegistry();

private:
    struct Entry {
        StubSpec spec;
        mutable std::atomic<uint64_t> hits{0};
    };

    mutable std::mutex mu_;
    std::unordered_map<std::string, std::unique_ptr<Entry>> entries_;
};

} // namespace mali_bionic
