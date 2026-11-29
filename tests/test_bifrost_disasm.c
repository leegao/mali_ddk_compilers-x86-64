#include "bifrost_oracle_runtime/bifrost_disasm.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t pack_clause_header(
    uint8_t clause_type,
    uint8_t back_to_back,
    uint8_t dep_wait,
    uint8_t sb_slot,
    uint8_t flow,
    uint8_t tuple_enc,
    uint8_t const_cnt) {
    uint64_t w = 0;
    w |= (uint64_t)(clause_type & 0x3Fu);
    w |= (uint64_t)(back_to_back & 0x1u) << 7;
    w |= (uint64_t)(dep_wait & 0x7u) << 11;
    w |= (uint64_t)(sb_slot & 0x7u) << 14;
    w |= (uint64_t)(flow & 0x7u) << 19;
    w |= (uint64_t)(tuple_enc & 0xFu) << 22;
    w |= (uint64_t)(const_cnt & 0x7u) << 26;
    return w;
}

int main(void) {
    uint64_t hdr_word = pack_clause_header(
        /*clause_type=*/3, /*back_to_back=*/1, /*dep_wait=*/2,
        /*sb_slot=*/4, /*flow=*/3, /*tuple_enc=*/1, /*const_cnt=*/1);
    BifrostClauseHeader h = bifrost_decode_clause_header(hdr_word);
    assert(h.clause_type == 3);
    assert(h.back_to_back == 1);
    assert(h.dep_wait_mask == 2);
    assert(h.scoreboard_slot == 4);
    assert(h.flow_control == 3);
    assert(h.tuple_count == 1);
    assert(h.constant_count == 1);
    assert(strcmp(bifrost_clause_type_name(h.clause_type), "TEX") == 0);
    assert(strcmp(bifrost_flow_control_name(h.flow_control), "END_SHADER") == 0);

    /* tuple_enc == 0 encodes 8 tuples */
    BifrostClauseHeader h8 = bifrost_decode_clause_header(pack_clause_header(0, 0, 0, 0, 2, 0, 0));
    assert(h8.tuple_count == 8);

    /* Disassemble a synthetic 2-word (32-byte) clause with MBS2 v32 metadata */
    uint8_t buf[32];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, &hdr_word, sizeof(hdr_word));

    cmpbe_chunk_CMMN cmmn;
    memset(&cmmn, 0, sizeof(cmmn));
    cmmn.nof_ebin = 1;

    cmpbe_chunk_EBIN ebin;
    memset(&ebin, 0, sizeof(ebin));
    ebin.nof_reg = 6;
    ebin.nof_rmu = 4;
    ebin.bytecode.size = sizeof(buf);

    FILE* tmp = tmpfile();
    assert(tmp != NULL);
    size_t clauses = bifrost_disassemble_shader(tmp, buf, sizeof(buf), &cmmn, &ebin);
    assert(clauses == 1);

    /* Empty / short buffer returns 0 safely */
    assert(bifrost_disassemble_shader(tmp, buf, 8, NULL, NULL) == 0);
    fclose(tmp);

    printf("[PASS] test_bifrost_disasm (MBS2 v%d, clause header + metadata)\n",
           CMPBE_CHUNKS_ACTIVE_VERSION);
    return 0;
}
