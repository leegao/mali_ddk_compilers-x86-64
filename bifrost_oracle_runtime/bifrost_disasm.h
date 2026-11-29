#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cmpbe_chunks.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Decoded 43-bit Bifrost clause header extracted from bit [0..42] of word 0
 * of each 128-bit-aligned Bifrost instruction clause.
 */
typedef struct BifrostClauseHeader {
    uint8_t clause_type;
    uint8_t suppress_inf_nan;
    uint8_t back_to_back;
    uint8_t next_clause_dep;
    uint8_t dep_wait_mask;
    uint8_t scoreboard_slot;
    uint8_t staging_barrier;
    uint8_t next_clause_prefetch;
    uint8_t flow_control;
    uint8_t tuple_count;
    uint8_t constant_count;
    uint16_t next_message_flags;
} BifrostClauseHeader;

/** Decode the 43-bit clause header from the low 64-bit word of a Bifrost clause. */
BifrostClauseHeader bifrost_decode_clause_header(uint64_t word0_lo);

/** Return a short human-readable mnemonic for a Bifrost clause_type field. */
const char* bifrost_clause_type_name(uint8_t clause_type);

/** Return a short human-readable mnemonic for a Bifrost flow_control field. */
const char* bifrost_flow_control_name(uint8_t flow_control);

/**
 * Disassemble a Bifrost shader bytecode buffer at the clause-header and
 * 128-bit word level, emitting MBS2 CMMN/EBIN metadata when provided.
 *
 * Returns the number of decoded clauses (or 0 if bytecode is empty/unaligned).
 */
size_t bifrost_disassemble_shader(
    FILE* fp,
    const uint8_t* bytecode,
    size_t bytecode_size,
    const cmpbe_chunk_CMMN* cmmn,
    const cmpbe_chunk_EBIN* ebin);

#ifdef __cplusplus
}
#endif
