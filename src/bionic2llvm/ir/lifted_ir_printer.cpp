// Out-of-line LLVM IR text serialization and DWARF metadata emitter.
#include "ir/lifted_ir.hpp"

#include <fstream>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <unordered_set>

#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/raw_ostream.h"

namespace mali_bionic::lifter {

std::string format_llvm_inst(const llvm::Value* v) {
    std::string s;
    llvm::raw_string_ostream os(s);
    static thread_local llvm::ModuleSlotTracker null_mst(nullptr, false);
    v->print(os, null_mst);
    os.flush();
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.erase(s.begin());
    }
    return s;
}

void Module::serialize_to(std::ostream& os) const {
    os << "; ModuleID = '" << name << "'\n";
    os << "source_filename = \"" << name << "\"\n";
    if (!data_layout.empty()) {
        os << "target datalayout = \"" << data_layout << "\"\n";
    }
    if (!target_triple.empty()) {
        os << "target triple = \"" << target_triple << "\"\n";
    }
    os << "\n";

    if (uses_excl_monitor) {
        os << "@__aot_excl_valid = linkonce_odr thread_local global i8 0, align 1\n";
        os << "@__aot_excl_addr = linkonce_odr thread_local global i64 0, align 8\n";
        os << "@__aot_excl_val = linkonce_odr thread_local global i64 0, align 8\n";
    }
    for (const auto& d : extra_decls) {
        os << d << "\n";
    }
    os << "\n";

    std::unordered_set<std::string> defined_names;
    for (const auto& fn : functions) {
        defined_names.insert(fn->name);
    }
    for (const auto& ext : external_guest_fns) {
        if (!defined_names.count(ext)) {
            os << "declare dso_local void @" << ext << "(ptr)\n";
        }
    }
    for (const auto& hle : external_hle_fns) {
        os << "declare dso_local void @" << hle << "(ptr)\n";
    }
    for (const auto& g : global_defs) {
        os << g << "\n";
    }
    os << "\n";

    int md_next_idx = needs_noalias_md ? 7 : 0;
    int dbg_cu_id = -1;
    int dbg_dwarf_ver_id = -1;
    int dbg_di_ver_id = -1;
    int dbg_subr_ty_id = -1;
    int dbg_empty_md_id = -1;
    std::unordered_map<std::string, int> dbg_file_ids;
    std::vector<std::string> dbg_md_lines;

    auto escape_di_str = [](const std::string& str) -> std::string {
        std::string out;
        out.reserve(str.size());
        for (unsigned char ch : str) {
            if (ch == '\\') out += "\\\\";
            else if (ch == '"') out += "\\\"";
            else if (ch >= 0x20 && ch < 0x7f) out.push_back(static_cast<char>(ch));
        }
        return out;
    };
    auto get_di_file = [&](const std::string& fname) -> int {
        auto it = dbg_file_ids.find(fname);
        if (it != dbg_file_ids.end()) return it->second;
        int id = md_next_idx++;
        dbg_file_ids[fname] = id;
        dbg_md_lines.push_back("!" + std::to_string(id) + " = !DIFile(filename: \"" + escape_di_str(fname) + "\", directory: \"\")");
        return id;
    };

    if (emit_debug_info && !functions.empty()) {
        dbg_dwarf_ver_id = md_next_idx++;
        dbg_md_lines.push_back("!" + std::to_string(dbg_dwarf_ver_id) + " = !{i32 7, !\"Dwarf Version\", i32 4}");
        dbg_di_ver_id = md_next_idx++;
        dbg_md_lines.push_back("!" + std::to_string(dbg_di_ver_id) + " = !{i32 2, !\"Debug Info Version\", i32 3}");
        int cu_file_id = get_di_file(debug_default_file);
        dbg_cu_id = md_next_idx++;
        dbg_md_lines.push_back("!" + std::to_string(dbg_cu_id) +
            " = distinct !DICompileUnit(language: DW_LANG_C, file: !" + std::to_string(cu_file_id) +
            ", producer: \"bionic2llvm\", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly)");
        dbg_empty_md_id = md_next_idx++;
        dbg_md_lines.push_back("!" + std::to_string(dbg_empty_md_id) + " = !{}");
        dbg_subr_ty_id = md_next_idx++;
        dbg_md_lines.push_back("!" + std::to_string(dbg_subr_ty_id) + " = !DISubroutineType(types: !" + std::to_string(dbg_empty_md_id) + ")");
    }

    for (const auto& fn : functions) {
        int sp_id = -1;
        int sp_file_id = -1;
        std::unordered_map<int, int> lex_file_scopes;
        std::unordered_map<uint64_t, int> loc_cache;
        if (emit_debug_info && dbg_cu_id >= 0) {
            std::string sp_file = debug_default_file;
            uint32_t sp_line = static_cast<uint32_t>(fn->entry_pc & 0xFFFFFFFFULL);
            auto dit = debug_line_map.find(fn->entry_pc);
            if (dit != debug_line_map.end() && !dit->second.file.empty() && dit->second.line > 0) {
                sp_file = dit->second.file;
                sp_line = dit->second.line;
            }
            sp_file_id = get_di_file(sp_file);
            sp_id = md_next_idx++;
            dbg_md_lines.push_back("!" + std::to_string(sp_id) +
                " = distinct !DISubprogram(name: \"" + escape_di_str(fn->name) +
                "\", scope: !" + std::to_string(sp_file_id) +
                ", file: !" + std::to_string(sp_file_id) +
                ", line: " + std::to_string(sp_line) +
                ", type: !" + std::to_string(dbg_subr_ty_id) +
                ", scopeLine: " + std::to_string(sp_line) +
                ", spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !" + std::to_string(dbg_cu_id) + ")");
        }

        os << "define " << fn->linkage << " " << type_str(fn->return_type) << " @" << fn->name
           << (fn->cpu_param_noalias
                   ? "(ptr noalias noundef nonnull align 16 dereferenceable(1024) %c)"
                   : "(ptr noundef nonnull align 16 %c)")
           << (fn->is_inline_clone ? " alwaysinline nounwind" : " nounwind");
        if (sp_id >= 0) os << " !dbg !" << sp_id;
        os << " {\n";

        for (const auto& bb : fn->blocks) {
            os << bb->name << ":\n";
            uint64_t active_pc = (bb->name == "entry" || bb->name == "exit_ret") ? 0ULL : bb->start_pc;
            for (const auto& inst : bb->insts) {
                if (inst.dead) continue;
                if (inst.tag == OpTag::GuestInsnMarker) {
                    if (inst.guest_pc != 0) active_pc = inst.guest_pc;
                    if (emit_guest_markers && !inst.text.empty()) {
                        os << "  " << inst.text << "\n";
                    }
                    continue;
                }
                if (inst.guest_pc != 0) active_pc = inst.guest_pc;
                if (!inst.text.empty()) {
                    bool can_attach_dbg = (sp_id >= 0 && active_pc != 0 &&
                                           inst.text.find('\n') == std::string::npos &&
                                           inst.text.find(" = alloca ") == std::string::npos &&
                                           inst.text.find(" = phi ") == std::string::npos &&
                                           inst.text.front() != ';');
                    if (can_attach_dbg) {
                        auto lcit = loc_cache.find(active_pc);
                        int loc_id = -1;
                        if (lcit != loc_cache.end()) {
                            loc_id = lcit->second;
                        } else {
                            std::string lfile = debug_default_file;
                            uint32_t lline = static_cast<uint32_t>(active_pc & 0xFFFFFFFFULL);
                            uint32_t lcol = 0;
                            auto dit = debug_line_map.find(active_pc);
                            if (dit != debug_line_map.end() && !dit->second.file.empty() && dit->second.line > 0) {
                                lfile = dit->second.file;
                                lline = dit->second.line;
                                lcol = dit->second.col;
                            }
                            int f_id = get_di_file(lfile);
                            int scope_id = sp_id;
                            if (f_id != sp_file_id) {
                                auto lsit = lex_file_scopes.find(f_id);
                                if (lsit != lex_file_scopes.end()) {
                                    scope_id = lsit->second;
                                } else {
                                    scope_id = md_next_idx++;
                                    lex_file_scopes[f_id] = scope_id;
                                    dbg_md_lines.push_back("!" + std::to_string(scope_id) +
                                        " = !DILexicalBlockFile(scope: !" + std::to_string(sp_id) +
                                        ", file: !" + std::to_string(f_id) + ", discriminator: 0)");
                                }
                            }
                            loc_id = md_next_idx++;
                            loc_cache[active_pc] = loc_id;
                            dbg_md_lines.push_back("!" + std::to_string(loc_id) +
                                " = !DILocation(line: " + std::to_string(lline) +
                                ", column: " + std::to_string(lcol) +
                                ", scope: !" + std::to_string(scope_id) + ")");
                        }
                        os << "  " << inst.text << ", !dbg !" << loc_id << "\n";
                    } else {
                        os << "  " << inst.text << "\n";
                    }
                }
            }
            if (!bb->has_terminator()) {
                os << "  ret void\n";
            }
        }
        os << "}\n\n";
    }

    for (const auto& raw_fn : extra_raw_functions) {
        os << raw_fn << "\n\n";
    }
    for (const auto& attr : extra_attrs) {
        os << attr << "\n";
    }

    if (needs_noalias_md) {
        os << "!0 = !{!\"ultratears.aa.domain\"}\n";
        os << "!1 = !{!\"ultratears.aa.cpu_state\", !0}\n";
        os << "!2 = !{!\"ultratears.aa.guest_mem\", !0}\n";
        os << "!3 = !{!1}\n";
        os << "!4 = !{!2}\n";
        os << "!5 = !{!\"ultratears.aa.guest_stack\", !0}\n";
        os << "!6 = !{!5}\n";
    }
    if (dbg_cu_id >= 0) {
        os << "!llvm.dbg.cu = !{!" << dbg_cu_id << "}\n";
        os << "!llvm.module.flags = !{!" << dbg_dwarf_ver_id << ", !" << dbg_di_ver_id << "}\n";
        for (const auto& ml : dbg_md_lines) {
            os << ml << "\n";
        }
    }

    // Emit LLVM named metadata for benchmark chunk serialization
    if (chunk_meta.present) {
        int chunk_node_idx = md_next_idx++;
        os << "!ultratears.chunk = !{!" << chunk_node_idx << "}\n";
        os << "!" << chunk_node_idx << " = !{!\"" << chunk_meta.chunk_id << "\", i64 " << chunk_meta.num_functions
           << ", i64 " << chunk_meta.pc_lo << ", i64 " << chunk_meta.pc_hi << "}\n";
    }
}

std::string Module::serialize() const {
    std::ostringstream os;
    serialize_to(os);
    return os.str();
}

// Stream the module IR straight to disk, avoiding the extra full-text copy
// that serialize() would otherwise hold in memory. Returns bytes written.
size_t Module::serialize_to_file(const std::string& path) const {
    std::ofstream out(path, std::ios::binary);
    if (!out) return 0;
    serialize_to(out);
    std::streampos pos = out.tellp();
    out.close();
    if (!out || pos <= 0) return 0;
    return static_cast<size_t>(pos);
}

} // namespace mali_bionic::lifter
