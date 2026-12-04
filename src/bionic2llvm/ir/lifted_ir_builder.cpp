// Out-of-line LLVM IR AST & IRBuilder implementation.
#include "ir/lifted_ir.hpp"

#include <algorithm>
#include <cassert>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/NoFolder.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/AtomicOrdering.h"
#include "llvm/TargetParser/Triple.h"

namespace mali_bionic::lifter {

namespace {

llvm::AtomicOrdering to_llvm_atomic_ordering(AtomicOrdering ord) {
    switch (ord) {
        case AtomicOrdering::NotAtomic:              return llvm::AtomicOrdering::NotAtomic;
        case AtomicOrdering::Unordered:              return llvm::AtomicOrdering::Unordered;
        case AtomicOrdering::Monotonic:              return llvm::AtomicOrdering::Monotonic;
        case AtomicOrdering::Acquire:                return llvm::AtomicOrdering::Acquire;
        case AtomicOrdering::Release:                return llvm::AtomicOrdering::Release;
        case AtomicOrdering::AcquireRelease:         return llvm::AtomicOrdering::AcquireRelease;
        case AtomicOrdering::SequentiallyConsistent: return llvm::AtomicOrdering::SequentiallyConsistent;
    }
    return llvm::AtomicOrdering::SequentiallyConsistent;
}

llvm::CallInst::TailCallKind to_llvm_tail_call_kind(TailCallKind tck) {
    switch (tck) {
        case TailCallKind::None:     return llvm::CallInst::TCK_None;
        case TailCallKind::Tail:     return llvm::CallInst::TCK_Tail;
        case TailCallKind::MustTail: return llvm::CallInst::TCK_MustTail;
        case TailCallKind::NoTail:   return llvm::CallInst::TCK_NoTail;
    }
    return llvm::CallInst::TCK_None;
}

llvm::CmpInst::Predicate parse_icmp_pred(const char* pred) {
    if (std::strcmp(pred, "eq") == 0)  return llvm::CmpInst::ICMP_EQ;
    if (std::strcmp(pred, "ne") == 0)  return llvm::CmpInst::ICMP_NE;
    if (std::strcmp(pred, "ugt") == 0) return llvm::CmpInst::ICMP_UGT;
    if (std::strcmp(pred, "uge") == 0) return llvm::CmpInst::ICMP_UGE;
    if (std::strcmp(pred, "ult") == 0) return llvm::CmpInst::ICMP_ULT;
    if (std::strcmp(pred, "ule") == 0) return llvm::CmpInst::ICMP_ULE;
    if (std::strcmp(pred, "sgt") == 0) return llvm::CmpInst::ICMP_SGT;
    if (std::strcmp(pred, "sge") == 0) return llvm::CmpInst::ICMP_SGE;
    if (std::strcmp(pred, "slt") == 0) return llvm::CmpInst::ICMP_SLT;
    if (std::strcmp(pred, "sle") == 0) return llvm::CmpInst::ICMP_SLE;
    return llvm::CmpInst::ICMP_EQ;
}

} // namespace

const char* type_str(TypeKind t) {
    switch (t) {
        case TypeKind::Void:     return "void";
        case TypeKind::Int1:     return "i1";
        case TypeKind::Int8:     return "i8";
        case TypeKind::Int16:    return "i16";
        case TypeKind::Int32:    return "i32";
        case TypeKind::Int64:    return "i64";
        case TypeKind::Int128:   return "i128";
        case TypeKind::Float:    return "float";
        case TypeKind::Double:   return "double";
        case TypeKind::Pointer:  return "ptr";
        case TypeKind::Vec16xI8: return "<16 x i8>";
        case TypeKind::Vec8xI16: return "<8 x i16>";
        case TypeKind::Vec4xI32: return "<4 x i32>";
        case TypeKind::Vec2xI64: return "<2 x i64>";
        case TypeKind::Vec4xF32: return "<4 x float>";
        case TypeKind::Vec2xF64: return "<2 x double>";
        case TypeKind::Vec8xI8:  return "<8 x i8>";
        case TypeKind::Vec4xI16: return "<4 x i16>";
        case TypeKind::Vec2xI32: return "<2 x i32>";
        case TypeKind::Vec2xF32: return "<2 x float>";
        case TypeKind::Vec16xI1: return "<16 x i1>";
        case TypeKind::Vec8xI1:  return "<8 x i1>";
        case TypeKind::Vec4xI1:  return "<4 x i1>";
        case TypeKind::Vec2xI1:  return "<2 x i1>";
        case TypeKind::Vec4xI8:  return "<4 x i8>";
        case TypeKind::Vec2xI8:  return "<2 x i8>";
        case TypeKind::Vec2xI16: return "<2 x i16>";
    }
    return "i64";
}


llvm::Type* to_llvm_type(llvm::LLVMContext& ctx, TypeKind t) {
    switch (t) {
        case TypeKind::Void:     return llvm::Type::getVoidTy(ctx);
        case TypeKind::Int1:     return llvm::Type::getInt1Ty(ctx);
        case TypeKind::Int8:     return llvm::Type::getInt8Ty(ctx);
        case TypeKind::Int16:    return llvm::Type::getInt16Ty(ctx);
        case TypeKind::Int32:    return llvm::Type::getInt32Ty(ctx);
        case TypeKind::Int64:    return llvm::Type::getInt64Ty(ctx);
        case TypeKind::Int128:   return llvm::Type::getInt128Ty(ctx);
        case TypeKind::Float:    return llvm::Type::getFloatTy(ctx);
        case TypeKind::Double:   return llvm::Type::getDoubleTy(ctx);
        case TypeKind::Pointer:  return llvm::PointerType::getUnqual(ctx);
        case TypeKind::Vec16xI8: return llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 16);
        case TypeKind::Vec8xI16: return llvm::FixedVectorType::get(llvm::Type::getInt16Ty(ctx), 8);
        case TypeKind::Vec4xI32: return llvm::FixedVectorType::get(llvm::Type::getInt32Ty(ctx), 4);
        case TypeKind::Vec2xI64: return llvm::FixedVectorType::get(llvm::Type::getInt64Ty(ctx), 2);
        case TypeKind::Vec4xF32: return llvm::FixedVectorType::get(llvm::Type::getFloatTy(ctx), 4);
        case TypeKind::Vec2xF64: return llvm::FixedVectorType::get(llvm::Type::getDoubleTy(ctx), 2);
        case TypeKind::Vec8xI8:  return llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 8);
        case TypeKind::Vec4xI16: return llvm::FixedVectorType::get(llvm::Type::getInt16Ty(ctx), 4);
        case TypeKind::Vec2xI32: return llvm::FixedVectorType::get(llvm::Type::getInt32Ty(ctx), 2);
        case TypeKind::Vec2xF32: return llvm::FixedVectorType::get(llvm::Type::getFloatTy(ctx), 2);
        case TypeKind::Vec16xI1: return llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), 16);
        case TypeKind::Vec8xI1:  return llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), 8);
        case TypeKind::Vec4xI1:  return llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), 4);
        case TypeKind::Vec2xI1:  return llvm::FixedVectorType::get(llvm::Type::getInt1Ty(ctx), 2);
        case TypeKind::Vec4xI8:  return llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 4);
        case TypeKind::Vec2xI8:  return llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 2);
        case TypeKind::Vec2xI16: return llvm::FixedVectorType::get(llvm::Type::getInt16Ty(ctx), 2);
    }
    return llvm::Type::getInt64Ty(ctx);
}


unsigned vec_lane_count(TypeKind vt) {
    switch (vt) {
        case TypeKind::Vec16xI8: return 16;
        case TypeKind::Vec8xI16: return 8;
        case TypeKind::Vec4xI32:
        case TypeKind::Vec4xF32: return 4;
        case TypeKind::Vec2xI64:
        case TypeKind::Vec2xF64:
        case TypeKind::Vec2xI32:
        case TypeKind::Vec2xF32:
        case TypeKind::Vec2xI1:
        case TypeKind::Vec2xI8:
        case TypeKind::Vec2xI16: return 2;
        case TypeKind::Vec4xI8:  return 4;
        case TypeKind::Vec4xI1:  return 4;
        case TypeKind::Vec8xI1:  return 8;
        case TypeKind::Vec16xI1: return 16;
        case TypeKind::Vec4xI16: return 4;
        case TypeKind::Vec8xI8:  return 8;
        default: return 1;
    }
}


TypeKind int_type_for_bits(unsigned bits) {
    switch (bits) {
        case 1:   return TypeKind::Int1;
        case 8:   return TypeKind::Int8;
        case 16:  return TypeKind::Int16;
        case 32:  return TypeKind::Int32;
        case 64:  return TypeKind::Int64;
        case 128: return TypeKind::Int128;
        default:  return TypeKind::Int64;
    }
}


TypeKind vec_int_type(unsigned sz) {
    switch (sz) {
        case 0: return TypeKind::Vec16xI8;
        case 1: return TypeKind::Vec8xI16;
        case 2: return TypeKind::Vec4xI32;
        default: return TypeKind::Vec2xI64;
    }
}


std::string strip_ssa_pct(const std::string& name) {
    if (!name.empty() && name[0] == '%') return name.substr(1);
    return name;
}

Value Value::imm(TypeKind t, uint64_t v) {
    if (t == TypeKind::Int1) {
        return Value{t, (v & 1) ? "true" : "false", true, v & 1, nullptr};
    }
    return Value{t, std::to_string(static_cast<int64_t>(v)), true, v, nullptr};
}

Value Value::imm_u64(uint64_t v) {
    return Value{TypeKind::Int64, std::to_string(v), true, v, nullptr};
}

Value Value::imm_i32(int64_t v) {
    return Value{TypeKind::Int32, std::to_string(static_cast<int32_t>(v)), true, static_cast<uint32_t>(v), nullptr};
}

Value Value::imm_i128(uint64_t lo, uint64_t hi) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "u0x%016" PRIx64 "%016" PRIx64, hi, lo);
    return Value{TypeKind::Int128, buf, true, lo, nullptr};
}

Value Value::global_sym(std::string sym) {
    if (!sym.empty() && sym[0] == '@') {
        return Value{TypeKind::Pointer, std::move(sym), true, 0, nullptr};
    }
    return Value{TypeKind::Pointer, "@" + std::move(sym), true, 0, nullptr};
}

bool BasicBlock::has_terminator() const {
        for (auto it = insts.rbegin(); it != insts.rend(); ++it) {
            if (it->dead || it->tag == OpTag::Comment || it->tag == OpTag::GuestInsnMarker) continue;
            if (it->tag == OpTag::UncondBranch || it->tag == OpTag::CondBranch ||
                it->tag == OpTag::Return || it->tag == OpTag::IndirectJump ||
                it->tag == OpTag::BrkTrap || it->tag == OpTag::UdfTrap) {
                return true;
            }
            if (it->text.rfind("ret ", 0) == 0 || it->text.rfind("br ", 0) == 0 ||
                it->text.rfind("switch ", 0) == 0 || it->text.rfind("unreachable", 0) == 0) {
                return true;
            }
            break;
        }
        return false;
    }


Function::Function() = default;
Function::~Function() = default;

BasicBlock* Function::create_block(const std::string& label, uint64_t pc) {
    auto it = block_map.find(label);
    if (it != block_map.end()) return it->second;
    auto bb = std::make_unique<BasicBlock>();
    bb->name = label;
    bb->start_pc = pc;
    if (parent_mod && llvm_fn) {
        bb->llvm_bb = llvm::BasicBlock::Create(parent_mod->context(), label, llvm_fn);
    }
    BasicBlock* ptr = bb.get();
    block_map[label] = ptr;
    blocks.push_back(std::move(bb));
    return ptr;
}


BasicBlock* Function::get_block(const std::string& label) const {
    auto it = block_map.find(label);
    return it != block_map.end() ? it->second : nullptr;
}

std::string Function::next_reg(const char* prefix) {
    return std::string("%") + prefix + "_" + std::to_string(next_ssa_id++);
}

void Function::register_ssa_value(const std::string& reg_name, llvm::Value* val) {
    if (!reg_name.empty() && val) {
        ssa_values[reg_name] = val;
    }
}

void Function::release_llvm_body() {
    if (parent_mod) parent_mod->llvm_body_retained = false;
    if (llvm_fn) llvm_fn->deleteBody();
    synthetic_ssa_vals.clear();
    ssa_values.clear();
}

Module::Module(std::string mod_name, std::string triple)
    : name(std::move(mod_name)),
      target_triple(std::move(triple)),
      llvm_ctx(std::make_unique<llvm::LLVMContext>()),
      llvm_mod(std::make_unique<llvm::Module>(name, *llvm_ctx)) {
        if (target_triple.find("aarch64") != std::string::npos || target_triple.find("arm64") != std::string::npos) {
            data_layout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128";
        } else if (target_triple.find("windows") != std::string::npos || target_triple.find("win32") != std::string::npos) {
            data_layout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128";
        } else {
            data_layout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128";
        }
        llvm_mod->setTargetTriple(llvm::Triple(target_triple));
        llvm_mod->setDataLayout(data_layout);
        init_runtime_declarations();
    }


Module::~Module() = default;

llvm::LLVMContext& Module::context() const { return *llvm_ctx; }
llvm::Module& Module::raw_module() const { return *llvm_mod; }

void Module::init_runtime_declarations() {
        auto& ctx = *llvm_ctx;
        auto* i32_ty = llvm::Type::getInt32Ty(ctx);
        auto* i64_ty = llvm::Type::getInt64Ty(ctx);
        auto* ptr_ty = llvm::PointerType::getUnqual(ctx);
        auto* void_ty = llvm::Type::getVoidTy(ctx);

        if (!llvm_mod->getNamedGlobal("g_fnprof")) {
            auto* g = new llvm::GlobalVariable(*llvm_mod, i32_ty, false,
                                               llvm::GlobalValue::ExternalLinkage, nullptr, "g_fnprof");
            g->setDSOLocal(true);
            g->setAlignment(llvm::Align(4));
        }
        if (!llvm_mod->getNamedGlobal("g_icache_pc")) {
            auto* arr_ty = llvm::ArrayType::get(i64_ty, 65536);
            auto* g = new llvm::GlobalVariable(*llvm_mod, arr_ty, false,
                                               llvm::GlobalValue::ExternalLinkage, nullptr, "g_icache_pc");
            g->setDSOLocal(true);
            g->setAlignment(llvm::Align(8));
        }
        if (!llvm_mod->getNamedGlobal("g_icache_fn")) {
            auto* arr_ty = llvm::ArrayType::get(ptr_ty, 65536);
            auto* g = new llvm::GlobalVariable(*llvm_mod, arr_ty, false,
                                               llvm::GlobalValue::ExternalLinkage, nullptr, "g_icache_fn");
            g->setDSOLocal(true);
            g->setAlignment(llvm::Align(8));
        }

        llvm_mod->getOrInsertFunction("fnprof_hit", llvm::FunctionType::get(void_ty, {i64_ty, i64_ty, i64_ty}, false));
        llvm_mod->getOrInsertFunction("rt_dispatch", llvm::FunctionType::get(void_ty, {ptr_ty}, false));
        llvm_mod->getOrInsertFunction("rt_svc", llvm::FunctionType::get(void_ty, {ptr_ty, i32_ty, i64_ty}, false));
        llvm_mod->getOrInsertFunction("rt_brk", llvm::FunctionType::get(void_ty, {ptr_ty, i32_ty, i64_ty}, false));
        llvm_mod->getOrInsertFunction("rt_udf", llvm::FunctionType::get(void_ty, {ptr_ty, i64_ty}, false));
        llvm_mod->getOrInsertFunction("rt_ticks", llvm::FunctionType::get(i64_ty, {}, false));
        llvm_mod->getOrInsertFunction("rt_fpcr_write_ext", llvm::FunctionType::get(void_ty, {ptr_ty, i64_ty}, false));
    }


bool Module::is_aarch64_target() const {
    return target_triple.find("aarch64") != std::string::npos ||
           target_triple.find("arm64") != std::string::npos;
}

bool Module::is_x86_64_target() const {
    return target_triple.find("x86_64") != std::string::npos ||
           target_triple.find("amd64") != std::string::npos;
}

Function* Module::create_function(const std::string& fname, uint64_t entry, uint64_t end,
                                  TypeKind ret_type, bool param_noalias) {
        auto fn = std::make_unique<Function>();
        fn->name = fname;
        fn->return_type = ret_type;
        fn->cpu_param_noalias = param_noalias;
        fn->entry_pc = entry;
        fn->end_pc = end;
        fn->parent_mod = this;

        auto* ptr_ty = llvm::PointerType::getUnqual(*llvm_ctx);
        auto* ret_ty = to_llvm_type(*llvm_ctx, ret_type);
        auto* fn_ty = llvm::FunctionType::get(ret_ty, {ptr_ty}, false);
        auto callee = llvm_mod->getOrInsertFunction(fname, fn_ty);
        fn->llvm_fn = llvm::dyn_cast<llvm::Function>(callee.getCallee());
        if (fn->llvm_fn) {
            fn->llvm_fn->setDSOLocal(true);
            fn->llvm_fn->addFnAttr(llvm::Attribute::NoUnwind);
            if (!fn->llvm_fn->arg_empty()) {
                llvm::Argument* arg0 = fn->llvm_fn->getArg(0);
                arg0->setName("c");
                if (param_noalias) {
                    arg0->addAttr(llvm::Attribute::NoAlias);
                }
                arg0->addAttr(llvm::Attribute::NoUndef);
                arg0->addAttr(llvm::Attribute::NonNull);
                arg0->addAttr(llvm::Attribute::getWithAlignment(*llvm_ctx, llvm::Align(16)));
                if (param_noalias) {
                    arg0->addAttr(llvm::Attribute::getWithDereferenceableBytes(*llvm_ctx, 1024));
                }
                fn->ssa_values["%c"] = arg0;
            }
        }

        Function* ptr = fn.get();
        fn_map[fname] = ptr;
        functions.push_back(std::move(fn));
        return ptr;
    }


void ModulePassManager::addPass(std::unique_ptr<ModulePass> pass) {
    passes_.push_back(std::move(pass));
}

bool ModulePassManager::run(Module& M) {
    bool changed = false;
    for (auto& pass : passes_) {
        changed |= pass->run(M);
    }
    return changed;
}

llvm::Constant* parse_vector_literal(llvm::Type* ty, const std::string& repr, llvm::LLVMContext& ctx) {
    auto* vec_ty = llvm::dyn_cast<llvm::VectorType>(ty);
    if (!vec_ty) return nullptr;
    llvm::Type* elem_ty = vec_ty->getElementType();
    size_t start = repr.find('<');
    size_t end = repr.rfind('>');
    if (start == std::string::npos || end == std::string::npos || end <= start) return nullptr;
    std::string body = repr.substr(start + 1, end - start - 1);

    std::vector<llvm::Constant*> elems;
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t comma = body.find(',', pos);
        std::string elem = body.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        size_t sp = elem.find_last_of(" \t");
        std::string val_str = (sp == std::string::npos) ? elem : elem.substr(sp + 1);
        if (val_str.empty()) break;
        if (elem_ty->isIntegerTy()) {
            bool neg = val_str[0] == '-';
            uint64_t uv = std::strtoull(neg ? val_str.c_str() + 1 : val_str.c_str(), nullptr, 10);
            if (neg) uv = static_cast<uint64_t>(-static_cast<int64_t>(uv));
            elems.push_back(llvm::ConstantInt::get(elem_ty, uv, /*isSigned=*/false));
        } else if (elem_ty->isFloatingPointTy()) {
            elems.push_back(llvm::ConstantFP::get(elem_ty, std::stod(val_str)));
        } else {
            return nullptr;
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    if (elems.empty()) return nullptr;

    unsigned n = llvm::cast<llvm::FixedVectorType>(vec_ty)->getNumElements();
    while (elems.size() < n) elems.push_back(elems.back());
    if (elems.size() > n) elems.resize(n);
    return llvm::ConstantVector::get(elems);
}


struct IRBuilder::Impl {
    llvm::IRBuilder<llvm::NoFolder> builder;
    explicit Impl(llvm::LLVMContext& ctx) : builder(ctx) {}
};

IRBuilder::IRBuilder(Function* fn, BasicBlock* bb)
    : fn_(fn),
      bb_(bb),
      impl_(std::make_unique<Impl>(fn->parent_mod ? fn->parent_mod->context() : get_fallback_context())) {
    if (bb_ && bb_->llvm_bb) {
        impl_->builder.SetInsertPoint(bb_->llvm_bb);
    }
}

IRBuilder::~IRBuilder() = default;
IRBuilder::IRBuilder(IRBuilder&&) noexcept = default;
IRBuilder& IRBuilder::operator=(IRBuilder&&) noexcept = default;

llvm::LLVMContext& IRBuilder::get_fallback_context() {
    static thread_local llvm::LLVMContext fallback_ctx;
    return fallback_ctx;
}

void IRBuilder::set_insert_point(BasicBlock* bb) {
        bb_ = bb;
        if (bb_ && bb_->llvm_bb) {
            impl_->builder.SetInsertPoint(bb_->llvm_bb);
        }
    }

BasicBlock* IRBuilder::insert_block() const { return bb_; }

Function* IRBuilder::cur_fn() const { return fn_; }

Function* IRBuilder::function() const { return fn_; }

llvm::LLVMContext& IRBuilder::context() const { return impl_->builder.getContext(); }

llvm::Type* IRBuilder::llvm_type(TypeKind t) const {
        return to_llvm_type(context(), t);
    }

llvm::Value* IRBuilder::resolve_llvm_value(const Value& v) {
        if (v.llvm_val) return v.llvm_val;
        auto& ctx = context();
        llvm::Type* ty = to_llvm_type(ctx, v.type);
        if (v.repr == "%c") {
            if (fn_ && fn_->llvm_fn && !fn_->llvm_fn->arg_empty()) {
                return fn_->llvm_fn->getArg(0);
            }
        }
        if (v.is_const) {
            if (v.repr == "zeroinitializer") {
                return llvm::Constant::getNullValue(ty);
            }
            if (v.repr == "poison") {
                return llvm::PoisonValue::get(ty);
            }
            if (v.repr == "undef") {
                return llvm::UndefValue::get(ty);
            }
            if (!v.repr.empty() && v.repr.front() == '<') {
                if (auto* cv = parse_vector_literal(ty, v.repr, ctx)) return cv;
                return llvm::Constant::getNullValue(ty);
            }
            if (v.type == TypeKind::Pointer && !v.repr.empty() && v.repr[0] == '@') {
                std::string gname = v.repr.substr(1);
                if (fn_ && fn_->parent_mod) {
                    if (auto* gv = fn_->parent_mod->llvm_mod->getNamedValue(gname)) {
                        return gv;
                    }
                    auto* g = new llvm::GlobalVariable(
                        *fn_->parent_mod->llvm_mod, llvm::Type::getInt8Ty(ctx), false,
                        llvm::GlobalValue::ExternalLinkage, nullptr, gname);
                    return g;
                }
            }
            if (v.type == TypeKind::Int128 && v.repr.rfind("u0x", 0) == 0) {
                llvm::APInt ap(128, v.repr.substr(3), 16);
                return llvm::ConstantInt::get(ctx, ap);
            }
            if (v.type == TypeKind::Float || v.type == TypeKind::Double) {
                return llvm::ConstantFP::get(ty, std::stod(v.repr));
            }
            return llvm::ConstantInt::get(ty, v.const_u64, !v.repr.empty() && v.repr[0] == '-');
        }
        if (fn_ && !v.repr.empty() && v.repr.front() == '%') {
            auto it = fn_->ssa_values.find(v.repr);
            if (it != fn_->ssa_values.end() && it->second->getType() == ty) {
                return it->second;
            }
            // Forward reference: create a named placeholder so the printed text
            // keeps the SSA name; the definition is expected elsewhere in the
            // function. Only SSA names (leading '%') get this treatment.
            auto arg = std::make_unique<llvm::Argument>(ty, strip_ssa_pct(v.repr));
            llvm::Value* ptr = arg.get();
            fn_->synthetic_ssa_vals.push_back(std::move(arg));
            fn_->ssa_values[v.repr] = ptr;
            return ptr;
        }
        return llvm::UndefValue::get(ty);
    }

std::string IRBuilder::format_insts(std::initializer_list<const llvm::Value*> vals) {
        std::ostringstream os;
        bool first = true;
        for (const llvm::Value* v : vals) {
            if (!v) continue;
            if (!first) os << "\n  ";
            os << format_llvm_inst(v);
            first = false;
        }
        return os.str();
    }

void IRBuilder::emit_inst(Instruction inst) {
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::emit_guest_marker(uint64_t pc, uint32_t word) {
        Instruction inst;
        inst.tag = OpTag::GuestInsnMarker;
        inst.guest_pc = pc;
        inst.insn_word = word;
        char buf[80];
        std::snprintf(buf, sizeof(buf), "; @pc 0x%" PRIx64 " word 0x%08x", pc, word);
        inst.text = buf;
        bb_->insts.push_back(std::move(inst));
    }

Value IRBuilder::binop(const char* op, TypeKind t, const Value& a, const Value& b, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Instruction::BinaryOps opc = llvm::Instruction::Add;
        if (std::strcmp(op, "add") == 0) opc = llvm::Instruction::Add;
        else if (std::strcmp(op, "sub") == 0) opc = llvm::Instruction::Sub;
        else if (std::strcmp(op, "mul") == 0) opc = llvm::Instruction::Mul;
        else if (std::strcmp(op, "udiv") == 0) opc = llvm::Instruction::UDiv;
        else if (std::strcmp(op, "sdiv") == 0) opc = llvm::Instruction::SDiv;
        else if (std::strcmp(op, "urem") == 0) opc = llvm::Instruction::URem;
        else if (std::strcmp(op, "srem") == 0) opc = llvm::Instruction::SRem;
        else if (std::strcmp(op, "shl") == 0) opc = llvm::Instruction::Shl;
        else if (std::strcmp(op, "lshr") == 0) opc = llvm::Instruction::LShr;
        else if (std::strcmp(op, "ashr") == 0) opc = llvm::Instruction::AShr;
        else if (std::strcmp(op, "and") == 0) opc = llvm::Instruction::And;
        else if (std::strcmp(op, "or") == 0) opc = llvm::Instruction::Or;
        else if (std::strcmp(op, "xor") == 0) opc = llvm::Instruction::Xor;
        else if (std::strcmp(op, "fadd") == 0) opc = llvm::Instruction::FAdd;
        else if (std::strcmp(op, "fsub") == 0) opc = llvm::Instruction::FSub;
        else if (std::strcmp(op, "fmul") == 0) opc = llvm::Instruction::FMul;
        else if (std::strcmp(op, "fdiv") == 0) opc = llvm::Instruction::FDiv;

        llvm::Value* lhs = resolve_llvm_value(a);
        llvm::Value* rhs = resolve_llvm_value(b);
        llvm::Value* res = impl_->builder.CreateBinOp(opc, lhs, rhs, strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = t;
        inst.op0 = a;
        inst.op1 = b;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = format_llvm_inst(res);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(t, r, res);
    }

Value IRBuilder::CreateAdd(TypeKind t, const Value& a, const Value& b) { return binop("add", t, a, b); }

Value IRBuilder::CreateSub(TypeKind t, const Value& a, const Value& b) { return binop("sub", t, a, b); }

Value IRBuilder::CreateMul(TypeKind t, const Value& a, const Value& b) { return binop("mul", t, a, b); }

Value IRBuilder::CreateUDiv(TypeKind t, const Value& a, const Value& b) { return binop("udiv", t, a, b); }

Value IRBuilder::CreateSDiv(TypeKind t, const Value& a, const Value& b) { return binop("sdiv", t, a, b); }

Value IRBuilder::CreateShl(TypeKind t, const Value& a, const Value& b) { return binop("shl", t, a, b); }

Value IRBuilder::CreateLShr(TypeKind t, const Value& a, const Value& b) { return binop("lshr", t, a, b); }

Value IRBuilder::CreateAShr(TypeKind t, const Value& a, const Value& b) { return binop("ashr", t, a, b); }

Value IRBuilder::CreateAnd(TypeKind t, const Value& a, const Value& b) { return binop("and", t, a, b); }

Value IRBuilder::CreateOr(TypeKind t, const Value& a, const Value& b) { return binop("or", t, a, b); }

Value IRBuilder::CreateXor(TypeKind t, const Value& a, const Value& b) { return binop("xor", t, a, b); }

Value IRBuilder::icmp(const char* pred, TypeKind t, const Value& a, const Value& b, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* lhs = resolve_llvm_value(a);
        llvm::Value* rhs = resolve_llvm_value(b);
        llvm::Value* res = impl_->builder.CreateICmp(parse_icmp_pred(pred), lhs, rhs, strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Int1;
        inst.op0 = a;
        inst.op1 = b;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = format_llvm_inst(res);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Int1, r, res);
    }

Value IRBuilder::CreateICmpEQ(TypeKind t, const Value& a, const Value& b, const char* prefix) {
        return icmp("eq", t, a, b, prefix);
    }

Value IRBuilder::CreateICmpNE(TypeKind t, const Value& a, const Value& b, const char* prefix) {
        return icmp("ne", t, a, b, prefix);
    }

Value IRBuilder::CreateVecICmpSExt(const char* pred, TypeKind vt, const Value& a, const Value& b) {
        std::string cmp_r = fn_->next_reg("vcmp");
        std::string sx_r = fn_->next_reg("vsx");
        llvm::Value* lhs = resolve_llvm_value(a);
        llvm::Value* rhs = resolve_llvm_value(b);
        llvm::Value* cmp_v = impl_->builder.CreateICmp(parse_icmp_pred(pred), lhs, rhs, strip_ssa_pct(cmp_r));
        llvm::Value* sx_v = impl_->builder.CreateSExt(cmp_v, llvm_type(vt), strip_ssa_pct(sx_r));
        fn_->register_ssa_value(cmp_r, cmp_v);
        fn_->register_ssa_value(sx_r, sx_v);

        Instruction inst1;
        inst1.tag = OpTag::RawIR;
        inst1.dst_reg = cmp_r;
        inst1.llvm_inst = llvm::dyn_cast<llvm::Instruction>(cmp_v);
        inst1.text = format_llvm_inst(cmp_v);
        bb_->insts.push_back(std::move(inst1));

        Instruction inst2;
        inst2.tag = OpTag::RawIR;
        inst2.dst_reg = sx_r;
        inst2.dst_type = vt;
        inst2.llvm_inst = llvm::dyn_cast<llvm::Instruction>(sx_v);
        inst2.text = format_llvm_inst(sx_v);
        bb_->insts.push_back(std::move(inst2));
        return Value::reg(vt, sx_r, sx_v);
    }

Value IRBuilder::CreateVecAbs(TypeKind vt, const Value& a, const Value& neg) {
        std::string cmp_r = fn_->next_reg("vcmp");
        std::string sel_r = fn_->next_reg("vsel");
        llvm::Value* av = resolve_llvm_value(a);
        llvm::Value* nv = resolve_llvm_value(neg);
        llvm::Value* zv = llvm::Constant::getNullValue(llvm_type(vt));
        llvm::Value* cmp_v = impl_->builder.CreateICmpSLT(av, zv, strip_ssa_pct(cmp_r));
        llvm::Value* sel_v = impl_->builder.CreateSelect(cmp_v, nv, av, strip_ssa_pct(sel_r));
        fn_->register_ssa_value(cmp_r, cmp_v);
        fn_->register_ssa_value(sel_r, sel_v);

        Instruction inst1;
        inst1.tag = OpTag::RawIR;
        inst1.dst_reg = cmp_r;
        inst1.llvm_inst = llvm::dyn_cast<llvm::Instruction>(cmp_v);
        inst1.text = format_llvm_inst(cmp_v);
        bb_->insts.push_back(std::move(inst1));

        Instruction inst2;
        inst2.tag = OpTag::RawIR;
        inst2.dst_reg = sel_r;
        inst2.dst_type = vt;
        inst2.llvm_inst = llvm::dyn_cast<llvm::Instruction>(sel_v);
        inst2.text = format_llvm_inst(sel_v);
        bb_->insts.push_back(std::move(inst2));
        return Value::reg(vt, sel_r, sel_v);
    }

Value IRBuilder::select(TypeKind t, const Value& cond, const Value& tv, const Value& fv, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* cv = resolve_llvm_value(cond);
        llvm::Value* tv_v = resolve_llvm_value(tv);
        llvm::Value* fv_v = resolve_llvm_value(fv);
        llvm::Value* res = impl_->builder.CreateSelect(cv, tv_v, fv_v, strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = t;
        inst.op0 = cond;
        inst.op1 = tv;
        inst.op2 = fv;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = format_llvm_inst(res);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(t, r, res);
    }

Value IRBuilder::cast(const char* op, const Value& v, TypeKind dst_t, const char* prefix) {
        if (v.type == dst_t) return v;
        std::string r = fn_->next_reg(prefix);
        llvm::Instruction::CastOps opc = llvm::Instruction::BitCast;
        if (std::strcmp(op, "zext") == 0) opc = llvm::Instruction::ZExt;
        else if (std::strcmp(op, "sext") == 0) opc = llvm::Instruction::SExt;
        else if (std::strcmp(op, "trunc") == 0) opc = llvm::Instruction::Trunc;
        else if (std::strcmp(op, "bitcast") == 0) opc = llvm::Instruction::BitCast;
        else if (std::strcmp(op, "inttoptr") == 0) opc = llvm::Instruction::IntToPtr;
        else if (std::strcmp(op, "ptrtoint") == 0) opc = llvm::Instruction::PtrToInt;
        else if (std::strcmp(op, "fpext") == 0) opc = llvm::Instruction::FPExt;
        else if (std::strcmp(op, "fptrunc") == 0) opc = llvm::Instruction::FPTrunc;
        else if (std::strcmp(op, "sitofp") == 0) opc = llvm::Instruction::SIToFP;
        else if (std::strcmp(op, "uitofp") == 0) opc = llvm::Instruction::UIToFP;
        else if (std::strcmp(op, "fptosi") == 0) opc = llvm::Instruction::FPToSI;
        else if (std::strcmp(op, "fptoui") == 0) opc = llvm::Instruction::FPToUI;

        llvm::Value* src = resolve_llvm_value(v);
        llvm::Value* res = impl_->builder.CreateCast(opc, src, llvm_type(dst_t), strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = dst_t;
        inst.op0 = v;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = format_llvm_inst(res);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(dst_t, r, res);
    }

Value IRBuilder::zext_or_trunc(const Value& v, TypeKind dst_t) {
        if (v.type == dst_t) return v;
        return cast(static_cast<int>(dst_t) > static_cast<int>(v.type) ? "zext" : "trunc", v, dst_t);
    }

Value IRBuilder::sext(const Value& v, TypeKind dst_t) {
        if (v.type == dst_t) return v;
        return cast("sext", v, dst_t);
    }

Value IRBuilder::bitcast(const Value& v, TypeKind dst_t) {
        if (v.type == dst_t) return v;
        return cast("bitcast", v, dst_t);
    }

Value IRBuilder::CreateIntToPtr(const Value& addr_i64, const char* prefix) {
        return cast("inttoptr", addr_i64, TypeKind::Pointer, prefix);
    }

Value IRBuilder::CreatePtrToInt(const Value& ptr_val, const char* prefix) {
        return cast("ptrtoint", ptr_val, TypeKind::Int64, prefix);
    }

Value IRBuilder::CreateExtractElementDyn(TypeKind vt, TypeKind et, const Value& vec, const Value& idx, const char* prefix) {
        (void)vt;
        std::string r = fn_->next_reg(prefix);
        llvm::Value* vec_v = resolve_llvm_value(vec);
        llvm::Value* idx_v = resolve_llvm_value(idx);
        llvm::Value* res = impl_->builder.CreateExtractElement(vec_v, idx_v, strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = et;
        inst.op0 = vec;
        inst.op1 = idx;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = r + " = extractelement " + std::string(type_str(vt)) + " " + vec.repr + ", " +
                    std::string(type_str(idx.type)) + " " + idx.repr;
        bb_->insts.push_back(std::move(inst));
        return Value::reg(et, r, res);
    }

Value IRBuilder::CreateExtractElement(TypeKind vt, TypeKind et, const Value& vec, unsigned idx, const char* prefix) {
        (void)vt;
        std::string r = fn_->next_reg(prefix);
        llvm::Value* vec_v = resolve_llvm_value(vec);
        llvm::Value* idx_v = impl_->builder.getInt32(idx);
        llvm::Value* res = impl_->builder.CreateExtractElement(vec_v, idx_v, strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = et;
        inst.op0 = vec;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = format_llvm_inst(res);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(et, r, res);
    }

Value IRBuilder::CreateInsertElement(TypeKind vt, const Value& vec, const Value& elt, unsigned idx, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* vec_v = resolve_llvm_value(vec);
        llvm::Value* elt_v = resolve_llvm_value(elt);
        llvm::Value* idx_v = impl_->builder.getInt32(idx);
        llvm::Value* res = impl_->builder.CreateInsertElement(vec_v, elt_v, idx_v, strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = vt;
        inst.op0 = vec;
        inst.op1 = elt;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = format_llvm_inst(res);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(vt, r, res);
    }

Value IRBuilder::CreateShuffleVector(TypeKind vt, const Value& a, const Value& b, const std::vector<int>& mask, const char* prefix, TypeKind out_vt) {
        TypeKind res_vt = (out_vt == TypeKind::Void) ? vt : out_vt;
        std::string r = fn_->next_reg(prefix);
        llvm::Value* av = resolve_llvm_value(a);
        llvm::Value* bv = resolve_llvm_value(b);
        llvm::Value* res = impl_->builder.CreateShuffleVector(av, bv, mask, strip_ssa_pct(r));
        if (res_vt == vt) {
            fn_->register_ssa_value(r, res);
        }

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = res_vt;
        inst.op0 = a;
        inst.op1 = b;
        inst.llvm_inst = (res_vt == vt) ? llvm::dyn_cast<llvm::Instruction>(res) : nullptr;
        inst.text = format_llvm_inst(res);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(res_vt, r, (res_vt == vt) ? res : nullptr);
    }

Value IRBuilder::CreateVolatileLoadGlobalI32(const std::string& global_name, unsigned align, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* gvar = resolve_llvm_value(Value::global_sym(global_name));
        llvm::LoadInst* ld = impl_->builder.CreateAlignedLoad(impl_->builder.getInt32Ty(), gvar, llvm::Align(align), true, strip_ssa_pct(r));
        fn_->register_ssa_value(r, ld);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Int32;
        inst.llvm_inst = ld;
        inst.text = format_llvm_inst(ld);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Int32, r, ld);
    }

Value IRBuilder::CreateAtomicLoad(TypeKind mt, const Value& ptr_val, unsigned align, AtomicOrdering ordering, const char* prefix, bool guest_noalias_md) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* pv = resolve_llvm_value(ptr_val);
        llvm::LoadInst* ld = impl_->builder.CreateAlignedLoad(llvm_type(mt), pv, llvm::Align(align), strip_ssa_pct(r));
        ld->setAtomic(to_llvm_atomic_ordering(ordering));
        fn_->register_ssa_value(r, ld);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = mt;
        inst.op0 = ptr_val;
        inst.llvm_inst = ld;
        inst.text = format_llvm_inst(ld) + ((guest_noalias_md && fn_->parent_mod->needs_noalias_md) ? ", !alias.scope !4, !noalias !3" : "");
        bb_->insts.push_back(std::move(inst));
        return Value::reg(mt, r, ld);
    }

void IRBuilder::CreateAtomicStore(TypeKind mt, const Value& val, const Value& ptr_val, unsigned align, AtomicOrdering ordering, bool guest_noalias_md) {
        (void)mt;
        llvm::Value* vv = resolve_llvm_value(val);
        llvm::Value* pv = resolve_llvm_value(ptr_val);
        llvm::StoreInst* st = impl_->builder.CreateAlignedStore(vv, pv, llvm::Align(align));
        st->setAtomic(to_llvm_atomic_ordering(ordering));

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.op0 = ptr_val;
        inst.op1 = val;
        inst.llvm_inst = st;
        inst.text = format_llvm_inst(st) + ((guest_noalias_md && fn_->parent_mod->needs_noalias_md) ? ", !alias.scope !4, !noalias !3" : "");
        bb_->insts.push_back(std::move(inst));
    }

llvm::GlobalVariable* IRBuilder::get_or_create_tls_global(const char* sym, TypeKind ty, unsigned align) {
        llvm::Module* m = fn_->parent_mod->llvm_mod.get();
        if (auto* existing = m->getNamedGlobal(sym)) return existing;
        llvm::Type* lt = llvm_type(ty);
        auto* gv = new llvm::GlobalVariable(
            *m, lt, /*isConstant=*/false,
            llvm::GlobalValue::LinkOnceODRLinkage,
            llvm::Constant::getNullValue(lt), sym,
            nullptr, llvm::GlobalValue::GeneralDynamicTLSModel);
        gv->setAlignment(llvm::Align(align));
        return gv;
    }

Value IRBuilder::CreateTlsLoad(TypeKind ty, const char* sym, unsigned align, const char* prefix) {
        fn_->parent_mod->uses_excl_monitor = true;
        std::string r = fn_->next_reg(prefix);
        auto* gv = get_or_create_tls_global(sym, ty, align);
        llvm::LoadInst* ld = impl_->builder.CreateAlignedLoad(llvm_type(ty), gv, llvm::Align(align), strip_ssa_pct(r));
        fn_->register_ssa_value(r, ld);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = ty;
        inst.llvm_inst = ld;
        inst.text = format_llvm_inst(ld);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(ty, r, ld);
    }

void IRBuilder::CreateTlsStore(TypeKind ty, const Value& val, const char* sym, unsigned align) {
        fn_->parent_mod->uses_excl_monitor = true;
        auto* gv = get_or_create_tls_global(sym, ty, align);
        llvm::Value* vv = resolve_llvm_value(val);
        llvm::StoreInst* st = impl_->builder.CreateAlignedStore(vv, gv, llvm::Align(align));
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.llvm_inst = st;
        inst.text = format_llvm_inst(st);
        bb_->insts.push_back(std::move(inst));
    }

Value IRBuilder::CreateAtomicCmpXchgOk(TypeKind mt, const Value& ptr_val, const Value& exp_val, const Value& new_val, unsigned align) {
        std::string cx_r = fn_->next_reg("cx");
        std::string ok_r = fn_->next_reg("cxok");
        llvm::Value* pv = resolve_llvm_value(ptr_val);
        llvm::Value* ev = resolve_llvm_value(exp_val);
        llvm::Value* nv = resolve_llvm_value(new_val);
        auto* cx = impl_->builder.CreateAtomicCmpXchg(
            pv, ev, nv, llvm::MaybeAlign(align),
            llvm::AtomicOrdering::SequentiallyConsistent,
            llvm::AtomicOrdering::SequentiallyConsistent);
        cx->setName(strip_ssa_pct(cx_r));
        auto* ok = impl_->builder.CreateExtractValue(cx, {1}, strip_ssa_pct(ok_r));
        fn_->register_ssa_value(cx_r, cx);
        fn_->register_ssa_value(ok_r, ok);

        Instruction inst1;
        inst1.tag = OpTag::RawIR;
        inst1.dst_reg = cx_r;
        inst1.llvm_inst = cx;
        inst1.text = format_llvm_inst(cx);
        bb_->insts.push_back(std::move(inst1));

        Instruction inst2;
        inst2.tag = OpTag::RawIR;
        inst2.dst_reg = ok_r;
        inst2.dst_type = TypeKind::Int1;
        inst2.llvm_inst = llvm::dyn_cast<llvm::Instruction>(ok);
        inst2.text = format_llvm_inst(ok);
        bb_->insts.push_back(std::move(inst2));
        return Value::reg(TypeKind::Int1, ok_r, ok);
    }

Value IRBuilder::CreateAtomicCmpXchgVal(TypeKind mt, const Value& ptr_val, const Value& exp_val, const Value& new_val, unsigned align) {
        std::string cx_r = fn_->next_reg("cas");
        std::string old_r = fn_->next_reg("casold");
        llvm::Value* pv = resolve_llvm_value(ptr_val);
        llvm::Value* ev = resolve_llvm_value(exp_val);
        llvm::Value* nv = resolve_llvm_value(new_val);
        auto* cx = impl_->builder.CreateAtomicCmpXchg(
            pv, ev, nv, llvm::MaybeAlign(align),
            llvm::AtomicOrdering::SequentiallyConsistent,
            llvm::AtomicOrdering::SequentiallyConsistent);
        cx->setName(strip_ssa_pct(cx_r));
        auto* old_v = impl_->builder.CreateExtractValue(cx, {0}, strip_ssa_pct(old_r));
        fn_->register_ssa_value(cx_r, cx);
        fn_->register_ssa_value(old_r, old_v);

        Instruction inst1;
        inst1.tag = OpTag::RawIR;
        inst1.dst_reg = cx_r;
        inst1.llvm_inst = cx;
        inst1.text = format_llvm_inst(cx);
        bb_->insts.push_back(std::move(inst1));

        Instruction inst2;
        inst2.tag = OpTag::RawIR;
        inst2.dst_reg = old_r;
        inst2.dst_type = mt;
        inst2.llvm_inst = llvm::dyn_cast<llvm::Instruction>(old_v);
        inst2.text = format_llvm_inst(old_v);
        bb_->insts.push_back(std::move(inst2));
        return Value::reg(mt, old_r, old_v);
    }

Value IRBuilder::CreateAtomicRMW(const char* rmw_op, TypeKind mt, const Value& ptr_val, const Value& val, unsigned align) {
        std::string r = fn_->next_reg("rmw");
        llvm::Value* pv = resolve_llvm_value(ptr_val);
        llvm::Value* vv = resolve_llvm_value(val);
        llvm::Instruction* raw_i = nullptr;
        llvm::AtomicRMWInst::BinOp op = llvm::AtomicRMWInst::Add;
        if (std::strcmp(rmw_op, "xchg") == 0) op = llvm::AtomicRMWInst::Xchg;
        else if (std::strcmp(rmw_op, "add") == 0) op = llvm::AtomicRMWInst::Add;
        else if (std::strcmp(rmw_op, "and") == 0) op = llvm::AtomicRMWInst::And;
        else if (std::strcmp(rmw_op, "xor") == 0) op = llvm::AtomicRMWInst::Xor;
        else if (std::strcmp(rmw_op, "or") == 0) op = llvm::AtomicRMWInst::Or;
        else if (std::strcmp(rmw_op, "max") == 0) op = llvm::AtomicRMWInst::Max;
        else if (std::strcmp(rmw_op, "min") == 0) op = llvm::AtomicRMWInst::Min;
        else if (std::strcmp(rmw_op, "umax") == 0) op = llvm::AtomicRMWInst::UMax;
        else if (std::strcmp(rmw_op, "umin") == 0) op = llvm::AtomicRMWInst::UMin;
        raw_i = impl_->builder.CreateAtomicRMW(op, pv, vv, llvm::MaybeAlign(align),
                                         llvm::AtomicOrdering::SequentiallyConsistent);
        raw_i->setName(strip_ssa_pct(r));
        fn_->register_ssa_value(r, raw_i);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = mt;
        inst.op0 = ptr_val;
        inst.op1 = val;
        inst.llvm_inst = raw_i;
        inst.text = format_llvm_inst(raw_i);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(mt, r, raw_i);
    }

Value IRBuilder::CreateCall(TypeKind ret_t, const std::string& callee_name, const std::vector<Value>& args, const char* prefix, OpTag tag) {
        std::string clean_name = (!callee_name.empty() && callee_name[0] == '@')
                               ? callee_name.substr(1)
                               : callee_name;
        std::vector<llvm::Type*> param_tys;
        std::vector<llvm::Value*> arg_vals;
        param_tys.reserve(args.size());
        arg_vals.reserve(args.size());
        for (const auto& a : args) {
            param_tys.push_back(llvm_type(a.type));
            arg_vals.push_back(resolve_llvm_value(a));
        }
        llvm::FunctionType* fty = llvm::FunctionType::get(llvm_type(ret_t), param_tys, false);
        llvm::FunctionCallee callee = fn_->parent_mod->llvm_mod->getOrInsertFunction(clean_name, fty);
        std::string r = (ret_t == TypeKind::Void) ? "" : fn_->next_reg(prefix);
        llvm::CallInst* call = impl_->builder.CreateCall(callee, arg_vals, strip_ssa_pct(r));
        if (!r.empty()) {
            fn_->register_ssa_value(r, call);
        }

        Instruction inst;
        inst.tag = tag;
        inst.dst_reg = r;
        inst.dst_type = ret_t;
        inst.llvm_inst = call;
        inst.text = format_llvm_inst(call);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(ret_t, r, call);
    }

Value IRBuilder::CreateAlloca(TypeKind t, unsigned align, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        unsigned al = align ? align : ((t == TypeKind::Int128 || t == TypeKind::Vec16xI8 ||
                                        t == TypeKind::Vec8xI16 || t == TypeKind::Vec4xI32 ||
                                        t == TypeKind::Vec2xI64 || t == TypeKind::Vec4xF32 ||
                                        t == TypeKind::Vec2xF64) ? 16 : (t == TypeKind::Int1 ? 1 : 8));
        llvm::AllocaInst* ai = impl_->builder.CreateAlloca(llvm_type(t), nullptr, strip_ssa_pct(r));
        fn_->register_ssa_value(r, ai);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Pointer;
        inst.llvm_inst = ai;
        inst.text = r + " = alloca " + std::string(type_str(t)) + ", align " + std::to_string(al);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Pointer, r, ai);
    }

Value IRBuilder::CreateNamedAlloca(TypeKind t, const std::string& exact_name, unsigned align) {
        std::string r = (!exact_name.empty() && exact_name[0] == '%') ? exact_name : ("%" + exact_name);
        unsigned al = align ? align : ((t == TypeKind::Int128) ? 16 : (t == TypeKind::Int1 ? 1 : 8));
        llvm::AllocaInst* ai = impl_->builder.CreateAlloca(llvm_type(t), nullptr, strip_ssa_pct(r));
        fn_->register_ssa_value(r, ai);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Pointer;
        inst.llvm_inst = ai;
        inst.text = r + " = alloca " + std::string(type_str(t)) + ", align " + std::to_string(al);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Pointer, r, ai);
    }

Value IRBuilder::CreateLoad(TypeKind t, const Value& ptr, unsigned align, OpTag tag, const char* prefix, const Value& guest_addr, uint64_t pc, int arch_reg) {
        std::string r = fn_->next_reg(prefix);
        unsigned al = align ? align : 1;
        llvm::LoadInst* ld = impl_->builder.CreateAlignedLoad(llvm_type(t), resolve_llvm_value(ptr),
                                                        llvm::Align(al), strip_ssa_pct(r));
        fn_->register_ssa_value(r, ld);
        Instruction inst;
        inst.tag = tag;
        inst.arch_reg = arch_reg;
        inst.dst_reg = r;
        inst.dst_type = t;
        inst.op0 = (tag == OpTag::GuestMemLoad && !guest_addr.repr.empty()) ? guest_addr : ptr;
        inst.guest_pc = pc;
        inst.align_bytes = static_cast<int>(al);
        inst.llvm_inst = ld;
        inst.text = r + " = load " + std::string(type_str(t)) + ", ptr " + ptr.repr + ", align " + std::to_string(al);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(t, r, ld);
    }

void IRBuilder::CreateStore(const Value& val, const Value& ptr, unsigned align, OpTag tag, const Value& guest_addr, uint64_t pc, int arch_reg) {
        unsigned al = align ? align : 1;
        llvm::StoreInst* st = impl_->builder.CreateAlignedStore(resolve_llvm_value(val), resolve_llvm_value(ptr),
                                                          llvm::Align(al));
        Instruction inst;
        inst.tag = tag;
        inst.arch_reg = arch_reg;
        inst.guest_pc = pc;
        inst.align_bytes = static_cast<int>(al);
        if (tag == OpTag::GuestMemStore) {
            inst.op0 = !guest_addr.repr.empty() ? guest_addr : ptr;
            inst.op1 = val;
        } else {
            inst.op0 = val;
            inst.op1 = ptr;
        }
        inst.llvm_inst = st;
        inst.text = "store " + std::string(type_str(val.type)) + " " + val.repr + ", ptr " + ptr.repr + ", align " + std::to_string(al);
        bb_->insts.push_back(std::move(inst));
    }

Value IRBuilder::CreateGEP_i8(const Value& base, const Value& byte_off, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* g = impl_->builder.CreateInBoundsGEP(llvm::Type::getInt8Ty(context()),
                                                    resolve_llvm_value(base),
                                                    resolve_llvm_value(byte_off), strip_ssa_pct(r));
        fn_->register_ssa_value(r, g);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Pointer;
        inst.op0 = base;
        inst.op1 = byte_off;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(g);
        inst.text = r + " = getelementptr inbounds i8, ptr " + base.repr + ", i64 " + byte_off.repr;
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Pointer, r, g);
    }

Value IRBuilder::CreateGEP_i8(const Value& base, int64_t byte_off, const char* prefix) {
        return CreateGEP_i8(base, Value::imm(TypeKind::Int64, static_cast<uint64_t>(byte_off)), prefix);
    }

Value IRBuilder::CreateGEP_ptr(const Value& base, const Value& idx, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* g = impl_->builder.CreateInBoundsGEP(llvm::PointerType::getUnqual(context()),
                                                    resolve_llvm_value(base),
                                                    resolve_llvm_value(idx), strip_ssa_pct(r));
        fn_->register_ssa_value(r, g);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Pointer;
        inst.op0 = base;
        inst.op1 = idx;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(g);
        inst.text = r + " = getelementptr inbounds ptr, ptr " + base.repr + ", i64 " + idx.repr;
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Pointer, r, g);
    }

Value IRBuilder::CreateFNeg(TypeKind t, const Value& v, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::Value* res = impl_->builder.CreateFNeg(resolve_llvm_value(v), strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = t;
        inst.op0 = v;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = r + " = fneg " + std::string(type_str(t)) + " " + v.repr;
        bb_->insts.push_back(std::move(inst));
        return Value::reg(t, r, res);
    }

Value IRBuilder::fcmp(const char* pred, TypeKind t, const Value& a, const Value& b, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        auto parseFCmpPred = [](const char* p) -> llvm::CmpInst::Predicate {
            if (!p) return llvm::CmpInst::FCMP_OEQ;
            if (std::strcmp(p, "oeq") == 0) return llvm::CmpInst::FCMP_OEQ;
            if (std::strcmp(p, "ogt") == 0) return llvm::CmpInst::FCMP_OGT;
            if (std::strcmp(p, "oge") == 0) return llvm::CmpInst::FCMP_OGE;
            if (std::strcmp(p, "olt") == 0) return llvm::CmpInst::FCMP_OLT;
            if (std::strcmp(p, "ole") == 0) return llvm::CmpInst::FCMP_OLE;
            if (std::strcmp(p, "one") == 0) return llvm::CmpInst::FCMP_ONE;
            if (std::strcmp(p, "ord") == 0) return llvm::CmpInst::FCMP_ORD;
            if (std::strcmp(p, "ueq") == 0) return llvm::CmpInst::FCMP_UEQ;
            if (std::strcmp(p, "ugt") == 0) return llvm::CmpInst::FCMP_UGT;
            if (std::strcmp(p, "uge") == 0) return llvm::CmpInst::FCMP_UGE;
            if (std::strcmp(p, "ult") == 0) return llvm::CmpInst::FCMP_ULT;
            if (std::strcmp(p, "ule") == 0) return llvm::CmpInst::FCMP_ULE;
            if (std::strcmp(p, "une") == 0) return llvm::CmpInst::FCMP_UNE;
            if (std::strcmp(p, "uno") == 0) return llvm::CmpInst::FCMP_UNO;
            if (std::strcmp(p, "true") == 0) return llvm::CmpInst::FCMP_TRUE;
            if (std::strcmp(p, "false") == 0) return llvm::CmpInst::FCMP_FALSE;
            return llvm::CmpInst::FCMP_OEQ;
        };
        llvm::Value* res = impl_->builder.CreateFCmp(
            parseFCmpPred(pred), resolve_llvm_value(a), resolve_llvm_value(b), strip_ssa_pct(r));
        fn_->register_ssa_value(r, res);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Int1;
        inst.op0 = a;
        inst.op1 = b;
        inst.llvm_inst = llvm::dyn_cast<llvm::Instruction>(res);
        inst.text = r + " = fcmp " + std::string(pred) + " " + std::string(type_str(t)) + " " + a.repr + ", " + b.repr;
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Int1, r, res);
    }

Value IRBuilder::CreatePhi(TypeKind t, const std::vector<std::pair<Value, std::string>>& incoming, const char* prefix) {
        std::string r = fn_->next_reg(prefix);
        llvm::PHINode* phi = impl_->builder.CreatePHI(
            llvm_type(t), static_cast<unsigned>(incoming.size()), strip_ssa_pct(r));
        std::ostringstream os;
        os << r << " = phi " << type_str(t) << " ";
        for (size_t i = 0; i < incoming.size(); ++i) {
            if (i > 0) os << ", ";
            os << "[ " << incoming[i].first.repr << ", %" << incoming[i].second << " ]";
            BasicBlock* pred_bb = fn_->create_block(incoming[i].second, 0);
            phi->addIncoming(resolve_llvm_value(incoming[i].first), pred_bb->llvm_bb);
        }
        fn_->register_ssa_value(r, phi);
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = t;
        inst.llvm_inst = phi;
        inst.text = os.str();
        bb_->insts.push_back(std::move(inst));
        return Value::reg(t, r, phi);
    }

void IRBuilder::CreateSwitch(const Value& cond, const std::string& def_label, const std::vector<std::pair<uint64_t, std::string>>& cases) {
        BasicBlock* def_bb = fn_->create_block(def_label, 0);
        llvm::Value* cond_v = resolve_llvm_value(cond);
        llvm::IntegerType* int_ty = llvm::cast<llvm::IntegerType>(cond_v->getType());
        llvm::SwitchInst* sw = impl_->builder.CreateSwitch(cond_v, def_bb->llvm_bb, static_cast<unsigned>(cases.size()));
        std::ostringstream os;
        os << "switch " << type_str(cond.type) << " " << cond.repr << ", label %" << def_label << " [ ";
        for (const auto& kv : cases) {
            os << type_str(cond.type) << " " << kv.first << ", label %" << kv.second << " ";
            BasicBlock* case_bb = fn_->create_block(kv.second, 0);
            sw->addCase(llvm::ConstantInt::get(int_ty, kv.first), case_bb->llvm_bb);
        }
        os << "]";
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.op0 = cond;
        inst.target_label = def_label;
        inst.llvm_inst = sw;
        inst.text = os.str();
        bb_->insts.push_back(std::move(inst));
    }

Value IRBuilder::CreateCallPtr(TypeKind ret_t, const Value& fn_ptr, const std::vector<Value>& args, OpTag tag, const char* prefix) {
        std::ostringstream os;
        std::string r;
        if (ret_t != TypeKind::Void) {
            r = fn_->next_reg(prefix);
            os << r << " = ";
        }
        os << "call " << type_str(ret_t) << " " << fn_ptr.repr << "(";
        std::vector<llvm::Type*> arg_tys;
        std::vector<llvm::Value*> arg_vals;
        arg_tys.reserve(args.size());
        arg_vals.reserve(args.size());
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) os << ", ";
            os << type_str(args[i].type) << " " << args[i].repr;
            arg_tys.push_back(llvm_type(args[i].type));
            arg_vals.push_back(resolve_llvm_value(args[i]));
        }
        os << ")";
        llvm::FunctionType* fty = llvm::FunctionType::get(llvm_type(ret_t), arg_tys, false);
        llvm::CallInst* call = impl_->builder.CreateCall(
            fty, resolve_llvm_value(fn_ptr), arg_vals,
            (ret_t == TypeKind::Void) ? "" : strip_ssa_pct(r));
        if (ret_t != TypeKind::Void) {
            fn_->register_ssa_value(r, call);
        }
        Instruction inst;
        inst.tag = tag;
        inst.dst_reg = r;
        inst.dst_type = ret_t;
        inst.op0 = fn_ptr;
        inst.llvm_inst = call;
        inst.text = os.str();
        bb_->insts.push_back(std::move(inst));
        return (ret_t == TypeKind::Void) ? Value{} : Value::reg(ret_t, r, call);
    }

void IRBuilder::CreateVoidCallPtr(const Value& fn_ptr, const std::vector<Value>& args, OpTag tag) {
        CreateCallPtr(TypeKind::Void, fn_ptr, args, tag);
    }

void IRBuilder::CreateVoidCall(const std::string& callee_name, const std::vector<Value>& args, OpTag tag) {
        CreateCall(TypeKind::Void, callee_name, args, "", tag);
    }

void IRBuilder::CreateBr(const std::string& target_label, uint64_t target_pc, OpTag tag) {
        BasicBlock* target_bb = fn_->create_block(target_label, target_pc);
        llvm::BranchInst* br = impl_->builder.CreateBr(target_bb->llvm_bb);
        Instruction inst;
        inst.tag = tag;
        inst.target_label = target_label;
        inst.branch_target = target_pc;
        inst.llvm_inst = br;
        inst.text = format_llvm_inst(br);
        bb_->insts.push_back(std::move(inst));
    }

Value IRBuilder::CreateCondEval(int cond_code, const std::string& out_reg, const Value& nzcv, std::string rendered_ir, llvm::Instruction* llvm_i) {
        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.cond_code = cond_code;
        inst.dst_reg = out_reg;
        inst.dst_type = TypeKind::Int1;
        inst.op0 = nzcv;
        inst.llvm_inst = llvm_i;
        inst.text = std::move(rendered_ir);
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Int1, out_reg, llvm_i);
    }

void IRBuilder::CreateGuestCondBr(const Value& cond_i1, const std::string& true_label, const std::string& false_label, int cond_code, uint64_t pc, uint64_t branch_target_pc) {
        BasicBlock* t_bb = fn_->create_block(true_label, branch_target_pc);
        BasicBlock* f_bb = fn_->create_block(false_label, pc + 4);
        llvm::Value* cv = resolve_llvm_value(cond_i1);
        llvm::BranchInst* br = impl_->builder.CreateCondBr(cv, t_bb->llvm_bb, f_bb->llvm_bb);
        Instruction inst;
        inst.tag = OpTag::CondBranch;
        inst.guest_pc = pc;
        inst.cond_code = cond_code;
        inst.op0 = cond_i1;
        inst.branch_target = branch_target_pc;
        inst.target_label = true_label;
        inst.false_label = false_label;
        inst.llvm_inst = br;
        inst.text = format_llvm_inst(br);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateCondBr(const Value& cond_i1, const std::string& true_label, const std::string& false_label, int cond_code, uint64_t pc, OpTag tag) {
        BasicBlock* t_bb = fn_->create_block(true_label);
        BasicBlock* f_bb = fn_->create_block(false_label);
        llvm::Value* cv = resolve_llvm_value(cond_i1);
        llvm::BranchInst* br = impl_->builder.CreateCondBr(cv, t_bb->llvm_bb, f_bb->llvm_bb);
        Instruction inst;
        inst.tag = tag;
        inst.guest_pc = pc;
        inst.cond_code = cond_code;
        inst.op0 = cond_i1;
        inst.target_label = true_label;
        inst.false_label = false_label;
        inst.llvm_inst = br;
        inst.text = format_llvm_inst(br);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateRetVoid(uint64_t pc) {
        llvm::ReturnInst* ret = impl_->builder.CreateRetVoid();
        Instruction inst;
        inst.tag = OpTag::Return;
        inst.guest_pc = pc;
        inst.llvm_inst = ret;
        inst.text = format_llvm_inst(ret);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateRet(const Value& val, uint64_t pc) {
        llvm::ReturnInst* ret = impl_->builder.CreateRet(resolve_llvm_value(val));
        Instruction inst;
        inst.tag = OpTag::Return;
        inst.guest_pc = pc;
        inst.op0 = val;
        inst.llvm_inst = ret;
        inst.text = format_llvm_inst(ret);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateFence(AtomicOrdering ord) {
        llvm::FenceInst* fence = impl_->builder.CreateFence(to_llvm_atomic_ordering(ord));
        Instruction inst;
        inst.tag = OpTag::MemBarrier;
        inst.llvm_inst = fence;
        inst.text = format_llvm_inst(fence);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateTailCallRet(const std::string& callee_name, TailCallKind tck, OpTag tag, uint64_t target_pc) {
        std::string clean_name = (!callee_name.empty() && callee_name[0] == '@')
                               ? callee_name.substr(1)
                               : callee_name;
        llvm::Type* ptr_ty = llvm_type(TypeKind::Pointer);
        llvm::FunctionType* fty = llvm::FunctionType::get(llvm_type(TypeKind::Void), {ptr_ty}, false);
        llvm::FunctionCallee callee = fn_->parent_mod->llvm_mod->getOrInsertFunction(clean_name, fty);
        llvm::CallInst* call = impl_->builder.CreateCall(callee, {resolve_llvm_value(Value::cpu_ptr())});
        call->setTailCallKind(to_llvm_tail_call_kind(tck));
        llvm::ReturnInst* ret = impl_->builder.CreateRetVoid();

        Instruction inst;
        inst.tag = tag;
        inst.branch_target = target_pc;
        inst.llvm_inst = call;
        inst.text = format_insts({call, ret});
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateDirectCall(const std::string& callee_name, uint64_t pc, uint64_t target_pc) {
        std::string clean_name = (!callee_name.empty() && callee_name[0] == '@')
                               ? callee_name.substr(1)
                               : callee_name;
        llvm::Type* ptr_ty = llvm_type(TypeKind::Pointer);
        llvm::FunctionType* fty = llvm::FunctionType::get(llvm_type(TypeKind::Void), {ptr_ty}, false);
        llvm::FunctionCallee callee = fn_->parent_mod->llvm_mod->getOrInsertFunction(clean_name, fty);
        llvm::CallInst* call = impl_->builder.CreateCall(callee, {resolve_llvm_value(Value::cpu_ptr())});

        Instruction inst;
        inst.tag = OpTag::DirectCall;
        inst.guest_pc = pc;
        inst.branch_target = target_pc;
        inst.llvm_inst = call;
        inst.text = format_llvm_inst(call);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateIndirectCall(const Value& target, uint64_t pc) {
        llvm::Type* ptr_ty = llvm_type(TypeKind::Pointer);
        llvm::FunctionType* fty = llvm::FunctionType::get(llvm_type(TypeKind::Void), {ptr_ty}, false);
        llvm::FunctionCallee callee = fn_->parent_mod->llvm_mod->getOrInsertFunction("rt_dispatch", fty);
        llvm::CallInst* call = impl_->builder.CreateCall(callee, {resolve_llvm_value(Value::cpu_ptr())});

        Instruction inst;
        inst.tag = OpTag::IndirectCall;
        inst.guest_pc = pc;
        inst.op0 = target;
        inst.llvm_inst = call;
        inst.text = format_llvm_inst(call);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::CreateUdfTrap(uint64_t pc) {
        llvm::Type* ptr_ty = llvm_type(TypeKind::Pointer);
        llvm::Type* i64_ty = llvm_type(TypeKind::Int64);
        llvm::FunctionType* fty = llvm::FunctionType::get(llvm_type(TypeKind::Void), {ptr_ty, i64_ty}, false);
        llvm::FunctionCallee callee = fn_->parent_mod->llvm_mod->getOrInsertFunction("rt_udf", fty);
        llvm::CallInst* call = impl_->builder.CreateCall(callee, {resolve_llvm_value(Value::cpu_ptr()), impl_->builder.getInt64(pc)});
        llvm::UnreachableInst* unr = impl_->builder.CreateUnreachable();

        Instruction inst;
        inst.tag = OpTag::UdfTrap;
        inst.guest_pc = pc;
        inst.llvm_inst = call;
        inst.text = format_insts({call, unr});
        bb_->insts.push_back(std::move(inst));
    }

Value IRBuilder::read_arch_reg(int reg, TypeKind t) {
        TypeKind storage_t = (reg >= 64) ? TypeKind::Int128 : TypeKind::Int64;
        std::string r = fn_->next_reg("r");
        std::string ptr_reg = r + ".p";
        int offset = (reg < 31) ? (reg * 8)
                   : (reg == 31) ? 256
                   : (reg == 32) ? 272
                   : (512 + (reg - 64) * 16);
        int align = (reg >= 64) ? 16 : 8;

        llvm::Value* cpu_v = resolve_llvm_value(Value::cpu_ptr());
        llvm::Value* gep = impl_->builder.CreateInBoundsGEP(
            impl_->builder.getInt8Ty(), cpu_v, impl_->builder.getInt64(offset), strip_ssa_pct(ptr_reg));
        llvm::LoadInst* ld = impl_->builder.CreateAlignedLoad(
            llvm_type(storage_t), gep, llvm::Align(align), strip_ssa_pct(r));
        fn_->register_ssa_value(ptr_reg, gep);
        fn_->register_ssa_value(r, ld);

        Instruction inst;
        inst.tag = OpTag::CpuRegRead;
        inst.arch_reg = reg;
        inst.dst_reg = r;
        inst.dst_type = storage_t;
        inst.llvm_inst = ld;
        inst.text = format_llvm_inst(gep) + "\n  " +
                    format_llvm_inst(ld) + (fn_->parent_mod->needs_noalias_md ? ", !alias.scope !3, !noalias !4" : "");
        bb_->insts.push_back(std::move(inst));

        Value val = Value::reg(storage_t, r, ld);
        if (t != storage_t) {
            if (storage_t == TypeKind::Int64 && t == TypeKind::Int32) {
                return cast("trunc", val, TypeKind::Int32);
            }
            if (storage_t == TypeKind::Int128 && (t == TypeKind::Vec16xI8 || t == TypeKind::Vec8xI16 ||
                t == TypeKind::Vec4xI32 || t == TypeKind::Vec2xI64 || t == TypeKind::Vec4xF32 || t == TypeKind::Vec2xF64)) {
                return bitcast(val, t);
            }
        }
        return val;
    }

void IRBuilder::write_arch_reg(int reg, const Value& v, OpTag tag, std::string prefix, int cmp_kind, unsigned cmp_sf, Value cmp_lhs, Value cmp_rhs, std::string cmp_res) {
        TypeKind storage_t = (reg >= 64) ? TypeKind::Int128 : TypeKind::Int64;
        Value store_val = v;
        if (v.type != storage_t) {
            if (storage_t == TypeKind::Int64 && v.type == TypeKind::Int32) {
                store_val = cast("zext", v, TypeKind::Int64);
            } else if (storage_t == TypeKind::Int64 && v.type == TypeKind::Int1) {
                store_val = cast("zext", v, TypeKind::Int64);
            } else if (storage_t == TypeKind::Int128 && (v.type == TypeKind::Int64 || v.type == TypeKind::Int32 ||
                       v.type == TypeKind::Int16 || v.type == TypeKind::Int8)) {
                store_val = cast("zext", v, TypeKind::Int128);
            } else if (storage_t == TypeKind::Int128) {
                store_val = bitcast(v, TypeKind::Int128);
            }
        }
        int offset = (reg < 31) ? (reg * 8)
                   : (reg == 31) ? 256
                   : (reg == 32) ? 272
                   : (512 + (reg - 64) * 16);
        int align = (reg >= 64) ? 16 : 8;
        std::string ptr_reg = fn_->next_reg("wp");

        llvm::Value* cpu_v = resolve_llvm_value(Value::cpu_ptr());
        llvm::Value* gep = impl_->builder.CreateInBoundsGEP(
            impl_->builder.getInt8Ty(), cpu_v, impl_->builder.getInt64(offset), strip_ssa_pct(ptr_reg));
        llvm::StoreInst* st = impl_->builder.CreateAlignedStore(
            resolve_llvm_value(store_val), gep, llvm::Align(align));
        fn_->register_ssa_value(ptr_reg, gep);

        Instruction inst;
        inst.tag = tag;
        inst.arch_reg = reg;
        inst.op0 = store_val;
        inst.op1 = cmp_lhs;
        inst.op2 = cmp_rhs;
        inst.cmp_kind = cmp_kind;
        inst.cmp_sf = cmp_sf;
        inst.dst_reg = std::move(cmp_res);
        inst.prefix_ir = std::move(prefix);
        inst.llvm_inst = st;
        std::string store_ir = format_llvm_inst(gep) + "\n  " +
                               format_llvm_inst(st) + (fn_->parent_mod->needs_noalias_md ? ", !alias.scope !3, !noalias !4" : "");
        inst.text = inst.prefix_ir.empty() ? store_ir : (inst.prefix_ir + "\n  " + store_ir);
        bb_->insts.push_back(std::move(inst));
    }

void IRBuilder::write_cpu_field_i64(int byte_offset, const Value& v) {
        Value v64 = (v.type == TypeKind::Int64) ? v : cast("zext", v, TypeKind::Int64);
        std::string ptr_reg = fn_->next_reg("fp");
        llvm::Value* cpu_v = resolve_llvm_value(Value::cpu_ptr());
        llvm::Value* gep = impl_->builder.CreateInBoundsGEP(
            impl_->builder.getInt8Ty(), cpu_v, impl_->builder.getInt64(byte_offset), strip_ssa_pct(ptr_reg));
        llvm::StoreInst* st = impl_->builder.CreateAlignedStore(
            resolve_llvm_value(v64), gep, llvm::Align(8));
        fn_->register_ssa_value(ptr_reg, gep);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.llvm_inst = st;
        inst.text = format_llvm_inst(gep) + "\n  " +
                    format_llvm_inst(st) + (fn_->parent_mod->needs_noalias_md ? ", !alias.scope !3, !noalias !4" : "");
        bb_->insts.push_back(std::move(inst));
    }

Value IRBuilder::read_cpu_field_i64(int byte_offset) {
        std::string ptr_reg = fn_->next_reg("fp");
        std::string r = fn_->next_reg("fv");
        llvm::Value* cpu_v = resolve_llvm_value(Value::cpu_ptr());
        llvm::Value* gep = impl_->builder.CreateInBoundsGEP(
            impl_->builder.getInt8Ty(), cpu_v, impl_->builder.getInt64(byte_offset), strip_ssa_pct(ptr_reg));
        llvm::LoadInst* ld = impl_->builder.CreateAlignedLoad(
            impl_->builder.getInt64Ty(), gep, llvm::Align(8), strip_ssa_pct(r));
        fn_->register_ssa_value(ptr_reg, gep);
        fn_->register_ssa_value(r, ld);

        Instruction inst;
        inst.tag = OpTag::RawIR;
        inst.dst_reg = r;
        inst.dst_type = TypeKind::Int64;
        inst.llvm_inst = ld;
        inst.text = format_llvm_inst(gep) + "\n  " +
                    format_llvm_inst(ld) + (fn_->parent_mod->needs_noalias_md ? ", !alias.scope !3, !noalias !4" : "");
        bb_->insts.push_back(std::move(inst));
        return Value::reg(TypeKind::Int64, r, ld);
    }

Value IRBuilder::guest_load(TypeKind t, const Value& addr_i64, uint64_t pc) {
        std::string p = fn_->next_reg("gmp");
        std::string r = fn_->next_reg("gml");
        llvm::Value* pv = impl_->builder.CreateIntToPtr(
            resolve_llvm_value(addr_i64), llvm_type(TypeKind::Pointer), strip_ssa_pct(p));
        llvm::LoadInst* ld = impl_->builder.CreateAlignedLoad(
            llvm_type(t), pv, llvm::Align(1), strip_ssa_pct(r));
        fn_->register_ssa_value(p, pv);
        fn_->register_ssa_value(r, ld);

        Instruction inst;
        inst.tag = OpTag::GuestMemLoad;
        inst.guest_pc = pc;
        inst.dst_reg = r;
        inst.dst_type = t;
        inst.op0 = addr_i64;
        inst.align_bytes = 1;
        inst.llvm_inst = ld;
        inst.text = format_insts({pv, ld});
        bb_->insts.push_back(std::move(inst));
        return Value::reg(t, r, ld);
    }

void IRBuilder::guest_store(TypeKind t, const Value& addr_i64, const Value& val, uint64_t pc) {
        (void)t;
        std::string p = fn_->next_reg("gmp");
        llvm::Value* pv = impl_->builder.CreateIntToPtr(
            resolve_llvm_value(addr_i64), llvm_type(TypeKind::Pointer), strip_ssa_pct(p));
        llvm::StoreInst* st = impl_->builder.CreateAlignedStore(
            resolve_llvm_value(val), pv, llvm::Align(1));
        fn_->register_ssa_value(p, pv);

        Instruction inst;
        inst.tag = OpTag::GuestMemStore;
        inst.guest_pc = pc;
        inst.op0 = addr_i64;
        inst.op1 = val;
        inst.align_bytes = 1;
        inst.llvm_inst = st;
        inst.text = format_insts({pv, st});
        bb_->insts.push_back(std::move(inst));
    }

} // namespace mali_bionic::lifter
