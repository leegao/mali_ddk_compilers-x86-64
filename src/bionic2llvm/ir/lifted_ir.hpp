// Core lifted IR declarations (LLVM-header-free).
#pragma once

#include <cstdint>
#include <initializer_list>
#include <iosfwd>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace llvm {
class Argument;
class BasicBlock;
class Constant;
class Function;
class GlobalVariable;
class Instruction;
class LLVMContext;
class Module;
class Type;
class Value;
} // namespace llvm

namespace mali_bionic::lifter {

enum class AtomicOrdering : uint8_t {
    NotAtomic = 0,
    Unordered = 1,
    Monotonic = 2,
    Acquire = 4,
    Release = 5,
    AcquireRelease = 6,
    SequentiallyConsistent = 7,
};

enum class TailCallKind : uint8_t {
    None = 0,
    Tail = 1,
    MustTail = 2,
    NoTail = 3,
};

enum class TypeKind : uint8_t {
    Void, Int1, Int8, Int16, Int32, Int64, Int128,
    Float, Double, Pointer,
    Vec16xI8, Vec8xI16, Vec4xI32, Vec2xI64, Vec4xF32, Vec2xF64,
    Vec8xI8, Vec4xI16, Vec2xI32, Vec2xF32,
    Vec16xI1, Vec8xI1, Vec4xI1, Vec2xI1,
    Vec4xI8, Vec2xI8, Vec2xI16,
};

const char* type_str(TypeKind t);
llvm::Type* to_llvm_type(llvm::LLVMContext& ctx, TypeKind t);
unsigned vec_lane_count(TypeKind vt);
TypeKind int_type_for_bits(unsigned bits);
TypeKind vec_int_type(unsigned sz);
std::string format_llvm_inst(const llvm::Value* v);
std::string strip_ssa_pct(const std::string& name);
llvm::Constant* parse_vector_literal(llvm::Type* ty, const std::string& repr, llvm::LLVMContext& ctx);

struct Value {
    TypeKind type = TypeKind::Int64;
    std::string repr;
    bool is_const = false;
    uint64_t const_u64 = 0;
    llvm::Value* llvm_val = nullptr;

    static Value reg(TypeKind t, std::string name, llvm::Value* lv = nullptr) {
        return Value{t, std::move(name), false, 0, lv};
    }
    static Value cpu_ptr(llvm::Value* lv = nullptr) {
        return Value{TypeKind::Pointer, "%c", false, 0, lv};
    }
    static Value imm(TypeKind t, uint64_t v);
    static Value imm_u64(uint64_t v);
    static Value imm_i32(int64_t v);
    static Value imm_i128(uint64_t lo, uint64_t hi);
    static Value zero_vec(TypeKind vt) { return Value{vt, "zeroinitializer", true, 0, nullptr}; }
    static Value poison(TypeKind vt) { return Value{vt, "poison", true, 0, nullptr}; }
    static Value imm_fp(TypeKind t, const std::string& repr) { return Value{t, repr, true, 0, nullptr}; }
    static Value global_sym(std::string sym);
};

enum class OpTag : uint8_t {
    RawIR, Comment, GuestInsnMarker, CpuRegRead, CpuRegWrite, FlagWrite,
    CondBranch, UncondBranch, DirectCall, IndirectCall, IndirectJump, Return,
    SysRegRead, SysRegWrite, SvcTrap, BrkTrap, UdfTrap, MemBarrier, DcZva,
    GuestMemLoad, GuestMemStore,
};

struct Instruction {
    OpTag tag = OpTag::RawIR;
    std::string text;
    std::string prefix_ir;
    std::string dst_reg;
    TypeKind dst_type = TypeKind::Void;
    llvm::Instruction* llvm_inst = nullptr;

    uint64_t guest_pc = 0;
    uint32_t insn_word = 0;
    int arch_reg = -1;
    int cond_code = -1;
    int cmp_kind = 0;
    unsigned cmp_sf = 1;
    int align_bytes = 1;
    bool is_stack_access = false;
    uint64_t branch_target = 0;
    std::string target_label;
    std::string false_label;
    Value op0{};
    Value op1{};
    Value op2{};
    uint32_t sys_key = 0;
    bool dead = false;
};

struct BasicBlock {
    std::string name;
    uint64_t start_pc = 0;
    llvm::BasicBlock* llvm_bb = nullptr;
    std::vector<Instruction> insts;
    std::vector<std::string> preds;
    std::vector<std::string> succs;

    bool has_terminator() const;
};

struct JumpTableInfo {
    bool is_all_labels = false;
    std::vector<uint64_t> targets;
};

struct Module;

struct Function {
    std::string name;
    std::string linkage = "dso_local";
    TypeKind return_type = TypeKind::Void;
    bool cpu_param_noalias = true;
    uint64_t entry_pc = 0;
    uint64_t end_pc = 0;
    std::string hle_symbol;
    bool has_all_labels = false;
    bool aapcs64_compliant = true;
    bool has_unknown_calls = false;
    bool modifies_fpcr = false;
    bool is_inline_clone = false;
    std::set<int> summary_reads;
    std::set<int> summary_writes;
    std::set<int> dead_on_return_regs;
    std::map<uint64_t, JumpTableInfo> jump_tables;
    std::set<uint64_t> label_pcs;
    std::set<uint64_t> direct_callee_pcs;
    std::map<uint64_t, uint32_t> raw_words;
    std::vector<std::unique_ptr<BasicBlock>> blocks;
    std::unordered_map<std::string, BasicBlock*> block_map;
    unsigned next_ssa_id = 1;

    Module* parent_mod = nullptr;
    llvm::Function* llvm_fn = nullptr;
    std::unordered_map<std::string, llvm::Value*> ssa_values;
    std::vector<std::unique_ptr<llvm::Argument>> synthetic_ssa_vals;

    Function();
    ~Function();
    BasicBlock* create_block(const std::string& label, uint64_t pc = 0);
    BasicBlock* get_block(const std::string& label) const;
    std::string next_reg(const char* prefix = "t");
    void register_ssa_value(const std::string& reg_name, llvm::Value* val);
    void release_llvm_body();
};

struct ChunkMetadata {
    bool present = false;
    std::string chunk_id;
    size_t num_functions = 0;
    uint64_t pc_lo = 0;
    uint64_t pc_hi = 0;
};

struct Module {
    std::string name;
    std::string target_triple;
    std::string data_layout;
    std::unique_ptr<llvm::LLVMContext> llvm_ctx;
    std::vector<std::unique_ptr<Function>> functions;
    std::unique_ptr<llvm::Module> llvm_mod;
    std::unordered_map<std::string, Function*> fn_map;
    std::set<std::string> external_guest_fns;
    std::set<std::string> external_hle_fns;
    std::vector<std::string> global_defs;
    std::vector<std::string> extra_raw_functions;
    ChunkMetadata chunk_meta;
    struct DebugLocInfo {
        std::string file;
        uint32_t line = 0;
        uint32_t col = 0;
    };
    bool needs_noalias_md = true;
    bool emit_debug_info = false;
    bool emit_guest_markers = false;
    std::string debug_default_file = "libGLES_mali.so";
    std::unordered_map<uint64_t, DebugLocInfo> debug_line_map;
    bool uses_aarch64_intrinsics = false;
    bool uses_x86_pause = false;
    bool uses_x86_crc32 = false;
    bool uses_excl_monitor = false;
    bool llvm_ir_complete = true;
    bool llvm_body_retained = true;
    bool llvm_ir_consumed = false;
    std::vector<std::string> extra_decls;
    std::vector<std::string> extra_attrs;

    explicit Module(std::string mod_name, std::string triple = "x86_64-w64-windows-gnu");
    ~Module();

    llvm::LLVMContext& context() const;
    llvm::Module& raw_module() const;
    bool has_complete_llvm_module() const {
        return llvm_mod != nullptr && llvm_ir_complete && llvm_body_retained &&
               !llvm_ir_consumed && !emit_debug_info &&
               extra_raw_functions.empty() && external_guest_fns.empty() &&
               !functions.empty();
    }
    void init_runtime_declarations();
    bool is_aarch64_target() const;
    bool is_x86_64_target() const;
    Function* create_function(const std::string& fname, uint64_t entry, uint64_t end,
                              TypeKind ret_type = TypeKind::Void, bool param_noalias = true);
    void serialize_to(std::ostream& os) const;
    std::string serialize() const;
    size_t serialize_to_file(const std::string& path) const;
};

template <typename Derived>
struct PassInfoMixin {
    static const char* name() { return Derived::static_name(); }
};

struct ModulePass {
    virtual ~ModulePass() = default;
    virtual const char* pass_name() const = 0;
    virtual bool run(Module& M) = 0;
};

class ModulePassManager {
public:
    void addPass(std::unique_ptr<ModulePass> pass);
    bool run(Module& M);

private:
    std::vector<std::unique_ptr<ModulePass>> passes_;
};

class IRBuilder {
public:
    explicit IRBuilder(Function* fn, BasicBlock* bb = nullptr);
    ~IRBuilder();
    IRBuilder(IRBuilder&&) noexcept;
    IRBuilder& operator=(IRBuilder&&) noexcept;

    void set_insert_point(BasicBlock* bb);
    BasicBlock* insert_block() const;
    Function* cur_fn() const;
    Function* function() const;
    llvm::LLVMContext& context() const;
    llvm::Type* llvm_type(TypeKind t) const;
    llvm::Value* resolve_llvm_value(const Value& v);
    static std::string format_insts(std::initializer_list<const llvm::Value*> vals);
    void emit_raw(std::string text, OpTag tag = OpTag::RawIR);
    void emit_inst(Instruction inst);
    void emit_guest_marker(uint64_t pc, uint32_t word);
    Value binop(const char* op, TypeKind t, const Value& a, const Value& b, const char* prefix = "t");
    Value CreateAdd(TypeKind t, const Value& a, const Value& b);
    Value CreateSub(TypeKind t, const Value& a, const Value& b);
    Value CreateMul(TypeKind t, const Value& a, const Value& b);
    Value CreateUDiv(TypeKind t, const Value& a, const Value& b);
    Value CreateSDiv(TypeKind t, const Value& a, const Value& b);
    Value CreateShl(TypeKind t, const Value& a, const Value& b);
    Value CreateLShr(TypeKind t, const Value& a, const Value& b);
    Value CreateAShr(TypeKind t, const Value& a, const Value& b);
    Value CreateAnd(TypeKind t, const Value& a, const Value& b);
    Value CreateOr(TypeKind t, const Value& a, const Value& b);
    Value CreateXor(TypeKind t, const Value& a, const Value& b);
    Value icmp(const char* pred, TypeKind t, const Value& a, const Value& b, const char* prefix = "cmp");
    Value CreateICmpEQ(TypeKind t, const Value& a, const Value& b, const char* prefix = "cmp");
    Value CreateICmpNE(TypeKind t, const Value& a, const Value& b, const char* prefix = "cmp");
    Value CreateVecICmpSExt(const char* pred, TypeKind vt, const Value& a, const Value& b);
    Value CreateVecAbs(TypeKind vt, const Value& a, const Value& neg);
    Value select(TypeKind t, const Value& cond, const Value& tv, const Value& fv, const char* prefix = "sel");
    Value cast(const char* op, const Value& v, TypeKind dst_t, const char* prefix = "c");
    Value zext_or_trunc(const Value& v, TypeKind dst_t);
    Value sext(const Value& v, TypeKind dst_t);
    Value bitcast(const Value& v, TypeKind dst_t);
    Value CreateIntToPtr(const Value& addr_i64, const char* prefix = "atp");
    Value CreatePtrToInt(const Value& ptr_val, const char* prefix = "p2i");
    Value CreateExtractElementDyn(TypeKind vt, TypeKind et, const Value& vec, const Value& idx, const char* prefix = "el");
    Value CreateExtractElement(TypeKind vt, TypeKind et, const Value& vec, unsigned idx, const char* prefix = "el");
    Value CreateInsertElement(TypeKind vt, const Value& vec, const Value& elt, unsigned idx, const char* prefix = "ins");
    Value CreateShuffleVector(TypeKind vt, const Value& a, const Value& b, const std::vector<int>& mask, const char* prefix = "shuf", TypeKind out_vt = TypeKind::Void);
    Value CreateVolatileLoadGlobalI32(const std::string& global_name, unsigned align, const char* prefix = "prof");
    Value CreateAtomicLoad(TypeKind mt, const Value& ptr_val, unsigned align, AtomicOrdering ordering, const char* prefix = "ldx", bool guest_noalias_md = true);
    void CreateAtomicStore(TypeKind mt, const Value& val, const Value& ptr_val, unsigned align, AtomicOrdering ordering, bool guest_noalias_md = true);
    llvm::GlobalVariable* get_or_create_tls_global(const char* sym, TypeKind ty, unsigned align);
    Value CreateTlsLoad(TypeKind ty, const char* sym, unsigned align, const char* prefix = "tls");
    void CreateTlsStore(TypeKind ty, const Value& val, const char* sym, unsigned align);
    Value CreateAtomicCmpXchgOk(TypeKind mt, const Value& ptr_val, const Value& exp_val, const Value& new_val, unsigned align);
    Value CreateAtomicCmpXchgVal(TypeKind mt, const Value& ptr_val, const Value& exp_val, const Value& new_val, unsigned align);
    Value CreateAtomicRMW(const char* rmw_op, TypeKind mt, const Value& ptr_val, const Value& val, unsigned align);
    Value CreateCall(TypeKind ret_t, const std::string& callee_name, const std::vector<Value>& args, const char* prefix = "call", OpTag tag = OpTag::RawIR);
    Value CreateAlloca(TypeKind t, unsigned align = 0, const char* prefix = "a");
    Value CreateNamedAlloca(TypeKind t, const std::string& exact_name, unsigned align = 0);
    Value CreateLoad(TypeKind t, const Value& ptr, unsigned align = 0, OpTag tag = OpTag::RawIR, const char* prefix = "ld", const Value& guest_addr = {}, uint64_t pc = 0, int arch_reg = -1);
    void CreateStore(const Value& val, const Value& ptr, unsigned align = 0, OpTag tag = OpTag::RawIR, const Value& guest_addr = {}, uint64_t pc = 0, int arch_reg = -1);
    Value CreateGEP_i8(const Value& base, const Value& byte_off, const char* prefix = "gep");
    Value CreateGEP_i8(const Value& base, int64_t byte_off, const char* prefix = "gep");
    Value CreateGEP_ptr(const Value& base, const Value& idx, const char* prefix = "slot");
    Value CreateFNeg(TypeKind t, const Value& v, const char* prefix = "fneg");
    Value fcmp(const char* pred, TypeKind t, const Value& a, const Value& b, const char* prefix = "fcmp");
    Value CreatePhi(TypeKind t, const std::vector<std::pair<Value, std::string>>& incoming, const char* prefix = "phi");
    void CreateSwitch(const Value& cond, const std::string& def_label, const std::vector<std::pair<uint64_t, std::string>>& cases);
    Value CreateCallPtr(TypeKind ret_t, const Value& fn_ptr, const std::vector<Value>& args, OpTag tag = OpTag::IndirectCall, const char* prefix = "c");
    void CreateVoidCallPtr(const Value& fn_ptr, const std::vector<Value>& args, OpTag tag = OpTag::IndirectCall);
    void CreateVoidCall(const std::string& callee_name, const std::vector<Value>& args, OpTag tag = OpTag::RawIR);
    void CreateBr(const std::string& target_label, uint64_t target_pc = 0, OpTag tag = OpTag::UncondBranch);
    Value CreateCondEval(int cond_code, const std::string& out_reg, const Value& nzcv, std::string rendered_ir, llvm::Instruction* llvm_i = nullptr);
    void CreateGuestCondBr(const Value& cond_i1, const std::string& true_label, const std::string& false_label, int cond_code, uint64_t pc, uint64_t branch_target_pc);
    void CreateCondBr(const Value& cond_i1, const std::string& true_label, const std::string& false_label, int cond_code = -1, uint64_t pc = 0, OpTag tag = OpTag::CondBranch);
    void CreateRetVoid(uint64_t pc = 0);
    void CreateRet(const Value& val, uint64_t pc = 0);
    void CreateFence(AtomicOrdering ord = AtomicOrdering::SequentiallyConsistent);
    void CreateTailCallRet(const std::string& callee_name, TailCallKind tck, OpTag tag = OpTag::Return, uint64_t target_pc = 0);
    void CreateDirectCall(const std::string& callee_name, uint64_t pc, uint64_t target_pc);
    void CreateIndirectCall(const Value& target, uint64_t pc);
    void CreateIndirectJump(const Value& target, uint64_t pc);
    void CreateUdfTrap(uint64_t pc);
    void CreateSvcTrap(uint32_t imm, uint64_t pc);
    void CreateBrkTrap(uint32_t imm, uint64_t pc);
    void CreateMemBarrier(uint32_t op2, uint64_t pc);
    void CreateDcZva(const Value& addr, uint64_t pc);
    void CreateSysRegRead(int rt, uint32_t key, uint64_t pc);
    void CreateSysRegWrite(const Value& val, uint32_t key, uint64_t pc);
    Value read_arch_reg(int reg, TypeKind t = TypeKind::Int64);
    void write_arch_reg(int reg, const Value& v, OpTag tag = OpTag::CpuRegWrite, std::string prefix = "", int cmp_kind = 0, unsigned cmp_sf = 1, Value cmp_lhs = {}, Value cmp_rhs = {}, std::string cmp_res = "");
    void write_cpu_field_i64(int byte_offset, const Value& v);
    Value read_cpu_field_i64(int byte_offset);
    Value guest_load(TypeKind t, const Value& addr_i64, uint64_t pc = 0);
    void guest_store(TypeKind t, const Value& addr_i64, const Value& val, uint64_t pc = 0);

private:
    Function* fn_;
    BasicBlock* bb_;
    struct Impl;
    std::unique_ptr<Impl> impl_;

    static llvm::LLVMContext& get_fallback_context();
};

} // namespace mali_bionic::lifter

