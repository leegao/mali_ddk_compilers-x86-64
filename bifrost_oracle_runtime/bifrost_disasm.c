#include "bifrost_disasm.h"

#include <inttypes.h>
#include <string.h>

static uint64_t read_le64(const uint8_t* p) {
    uint64_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

BifrostClauseHeader bifrost_decode_clause_header(uint64_t word0_lo) {
    BifrostClauseHeader h;
    h.clause_type = (uint8_t)(word0_lo & 0x3Fu);
    h.suppress_inf_nan = (uint8_t)((word0_lo >> 6) & 0x1u);
    h.back_to_back = (uint8_t)((word0_lo >> 7) & 0x1u);
    h.next_clause_dep = (uint8_t)((word0_lo >> 8) & 0x7u);
    h.dep_wait_mask = (uint8_t)((word0_lo >> 11) & 0x7u);
    h.scoreboard_slot = (uint8_t)((word0_lo >> 14) & 0x7u);
    h.staging_barrier = (uint8_t)((word0_lo >> 17) & 0x1u);
    h.next_clause_prefetch = (uint8_t)((word0_lo >> 18) & 0x1u);
    h.flow_control = (uint8_t)((word0_lo >> 19) & 0x7u);
    uint8_t tc_enc = (uint8_t)((word0_lo >> 22) & 0xFu);
    h.tuple_count = (tc_enc == 0) ? 8u : tc_enc;
    h.constant_count = (uint8_t)((word0_lo >> 26) & 0x7u);
    h.next_message_flags = (uint16_t)((word0_lo >> 29) & 0x3FFFu);
    return h;
}

const char* bifrost_clause_type_name(uint8_t clause_type) {
    switch (clause_type) {
        case 0: return "NONE";
        case 1: return "LOAD_VAR";
        case 2: return "UBO";
        case 3: return "TEX";
        case 4: return "LD_ST";
        case 5: return "BLEND";
        case 6: return "ZS_EMIT";
        case 7: return "ATEST";
        case 8: return "BARRIER";
        default: return "MSG_EXT";
    }
}

const char* bifrost_flow_control_name(uint8_t flow_control) {
    switch (flow_control) {
        case 0: return "LOOP";
        case 1: return "WRITE_VAL";
        case 2: return "NONE";
        case 3: return "END_SHADER";
        case 4: return "RECONVERGE";
        case 5: return "BRANCH";
        default: return "FLOW_EXT";
    }
}

/* Compute the number of 128-bit words occupied by a Bifrost clause:
 * 43-bit header + tuple_count * 78-bit tuples, rounded up to 128-bit words,
 * plus ceil(constant_count / 2) 128-bit words for 64-bit embedded constants.
 */
static size_t bifrost_clause_word_count(const BifrostClauseHeader* h) {
    size_t instr_bits = 43u + (size_t)h->tuple_count * 78u;
    size_t instr_words = (instr_bits + 127u) / 128u;
    size_t const_words = ((size_t)h->constant_count + 1u) / 2u;
    return instr_words + const_words;
}

size_t bifrost_disassemble_shader(
    FILE* fp,
    const uint8_t* bytecode,
    size_t bytecode_size,
    const cmpbe_chunk_CMMN* cmmn,
    const cmpbe_chunk_EBIN* ebin) {
    if (!fp || !bytecode || bytecode_size < 16) {
        return 0;
    }

    size_t total_words = bytecode_size / 16u;
    fprintf(fp, "; === Bifrost Shader Disassembly (MBS2 v%d, %zu bytes, %zu x 128-bit words) ===\n",
            CMPBE_CHUNKS_ACTIVE_VERSION, bytecode_size, total_words);
    if (ebin) {
        fprintf(fp, "; EBIN: work_regs=%u, uniform_regs=%u, bytecode_size=%u\n",
                (unsigned)ebin->nof_reg,
                (unsigned)ebin->nof_rmu,
                (unsigned)ebin->bytecode.size);
    }
    if (cmmn) {
        fprintf(fp, "; CMMN: nof_ebin=%u, uniform_symbols=%u\n",
                (unsigned)cmmn->nof_ebin,
                (unsigned)cmmn->suni.count);
    }

    size_t word_idx = 0;
    size_t clause_idx = 0;
    while (word_idx < total_words) {
        uint64_t w0_lo = read_le64(bytecode + word_idx * 16u);
        BifrostClauseHeader h = bifrost_decode_clause_header(w0_lo);
        size_t nwords = bifrost_clause_word_count(&h);
        if (nwords == 0) {
            nwords = 1;
        }
        if (word_idx + nwords > total_words) {
            nwords = total_words - word_idx;
        }

        fprintf(fp,
                "clause %zu @ +0x%04zx: type=%s(%u) flow=%s(%u) tuples=%u consts=%u "
                "sb=%u wait=0x%x next_dep=0x%x b2b=%u stg_bar=%u\n",
                clause_idx,
                word_idx * 16u,
                bifrost_clause_type_name(h.clause_type),
                (unsigned)h.clause_type,
                bifrost_flow_control_name(h.flow_control),
                (unsigned)h.flow_control,
                (unsigned)h.tuple_count,
                (unsigned)h.constant_count,
                (unsigned)h.scoreboard_slot,
                (unsigned)h.dep_wait_mask,
                (unsigned)h.next_clause_dep,
                (unsigned)h.back_to_back,
                (unsigned)h.staging_barrier);

        for (size_t k = 0; k < nwords; ++k) {
            const uint8_t* wp = bytecode + (word_idx + k) * 16u;
            uint64_t lo = read_le64(wp);
            uint64_t hi = read_le64(wp + 8u);
            fprintf(fp, "  w%zu: %016" PRIx64 "_%016" PRIx64 "\n", k, hi, lo);
        }

        word_idx += nwords;
        clause_idx++;
        if (h.flow_control == 3u) {
            break;
        }
    }

    return clause_idx;
}
