/* Copyright 2020 HPS/SAFARI Research Groups
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/***************************************************************************************
 * File         : pref_stride.c
 * Author       : HPS Research Group
 * Date         : 1/23/2005
 * Description  : Stride Prefetcher - Based on load's PC address
 ***************************************************************************************/

#include "prefetcher//pref_stridepc.h"

#include "globals/assert.h"
#include "globals/global_defs.h"
#include "globals/global_types.h"
#include "globals/global_vars.h"
#include "globals/utils.h"

#include "debug/debug.param.h"
#include "debug/debug_macros.h"
#include "debug/debug_print.h"

#include "core.param.h"
#include "general.param.h"
#include "memory/memory.param.h"
#include "prefetcher//pref_stridepc.param.h"
#include "prefetcher/pref.param.h"

#include "libs/hash_lib.h"
#include "libs/list_lib.h"
#include "prefetcher/pref_common.h"

#include "op.h"
#include "statistics.h"

/*
   stride prefetcher : Stride prefetcher based on the original stride work -
   Essentially use the load's PC to index into a table of prefetch entries
*/

/*
 * This prefetcher is implemented in a unified way where all cores share the same prefetcher instance.
 * As a result, the proc_id received as a parameter is ignored.
 */

/**************************************************************************************/
/* Macros */
#define DEBUG(args...) _DEBUG(DEBUG_PREF_STRIDEPC, ##args)

stridepc_prefetchers stridepc_prefetche_array;

/* Bounded online predictors. Addresses are cache-line addresses, not trace data. */
#define HYBRID_PC_ENTRIES 512
#define HYBRID_DELTA_ENTRIES 2048
#define HYBRID_RECENT_ENTRIES 256

typedef struct {
  Addr pc;
  Addr last_line;
  int stride;
  int previous_delta;
  int older_delta;
  unsigned char valid;
  unsigned char confidence;
  unsigned char history;
} Hybrid_PC;

typedef struct {
  Addr pc;
  int older;
  int recent;
  int prediction;
  unsigned char confidence;
  unsigned char valid;
} Hybrid_Delta;

typedef struct {
  Addr line;
  Counter event;
  Flag valid;
} Hybrid_Recent;

struct Hybrid_State_Struct {
  Hybrid_PC pc[HYBRID_PC_ENTRIES];
  Hybrid_Delta* delta;
  Hybrid_Recent recent[HYBRID_RECENT_ENTRIES];
  Counter events;
};

static unsigned hybrid_hash(Addr pc, int older, int recent) {
  return ((pc >> 2) ^ (pc >> 13) ^ ((unsigned)older * 2654435761u) ^
          ((unsigned)recent * 2246822519u)) & (HYBRID_DELTA_ENTRIES - 1);
}

static Hybrid_Delta* hybrid_lookup(struct Hybrid_State_Struct* state, Addr pc, int older, int recent) {
  Hybrid_Delta* entry = &state->delta[hybrid_hash(pc, older, recent)];
  return entry->valid && entry->pc == pc && entry->older == older && entry->recent == recent ? entry : NULL;
}

static void hybrid_train(Pref_StridePC* predictor, uns8 proc_id, Addr address, Addr pc, Flag hit) {
  struct Hybrid_State_Struct* state = predictor->hybrid;
  if (!pc)
    return;
  Addr line = address >> LOG2(DCACHE_LINE_SIZE);
  Hybrid_PC* entry = &state->pc[((pc >> 2) ^ (pc >> 11)) & (HYBRID_PC_ENTRIES - 1)];
  state->events++;
  if (!entry->valid || entry->pc != pc) {
    if (hit)
      return;
    memset(entry, 0, sizeof(*entry));
    entry->valid = TRUE;
    entry->pc = pc;
    entry->last_line = line;
    return;
  }
  if (line == entry->last_line)
    return;
  /* Compare first, avoiding unsigned wrap and oversized signed conversions. */
  Flag descending = line < entry->last_line;
  Addr magnitude = descending ? entry->last_line - line : line - entry->last_line;
  entry->last_line = line;
  if (magnitude > 32767) {
    entry->confidence = 0;
    entry->history = 0;
    return;
  }
  int delta = descending ? -(int)magnitude : (int)magnitude;
  if (delta == entry->stride) {
    if (entry->confidence < 3)
      entry->confidence++;
  } else if (entry->confidence) {
    entry->confidence--;
  } else {
    entry->stride = delta;
    entry->confidence = 1;
  }
  if (state->delta && entry->history >= 2) {
    Hybrid_Delta* transition = &state->delta[hybrid_hash(pc, entry->older_delta, entry->previous_delta)];
    if (!transition->valid || transition->pc != pc || transition->older != entry->older_delta ||
        transition->recent != entry->previous_delta) {
      transition->pc = pc;
      transition->older = entry->older_delta;
      transition->recent = entry->previous_delta;
      transition->prediction = delta;
      transition->confidence = 1;
      transition->valid = TRUE;
    } else if (transition->prediction == delta) {
      if (transition->confidence < 3)
        transition->confidence++;
    } else if (transition->confidence) {
      transition->confidence--;
    } else {
      transition->prediction = delta;
      transition->confidence = 1;
    }
  }
  entry->older_delta = entry->previous_delta;
  entry->previous_delta = delta;
  if (entry->history < 2)
    entry->history++;

  Addr predicted = line;
  int older = entry->older_delta;
  int recent = entry->previous_delta;
  unsigned steps = PREF_STRIDEPC_STARTDIS + PREF_STRIDEPC_DEGREE - 1;
  for (unsigned step = 0; step < steps; step++) {
    int prediction = 0;
    if (state->delta && entry->history >= 2) {
      Hybrid_Delta* transition = hybrid_lookup(state, pc, older, recent);
      if (transition && transition->confidence >= PREF_STRIDEPC_TRAINNUM)
        prediction = transition->prediction;
    }
    if (!prediction && entry->confidence >= PREF_STRIDEPC_TRAINNUM)
      prediction = entry->stride;
    if (!prediction)
      break;
    Addr next;
    if (prediction < 0) {
      if (predicted < (Addr)(-prediction))
        break;
      next = predicted - (Addr)(-prediction);
    } else {
      next = predicted + (Addr)prediction;
      if (next < predicted)
        break;
    }
    if ((next >> (58 - LOG2(DCACHE_LINE_SIZE))) != proc_id)
      break;
    predicted = next;
    older = recent;
    recent = prediction;
    if (step + 1 < PREF_STRIDEPC_STARTDIS || predicted == line)
      continue;
    Hybrid_Recent* filter = &state->recent[(predicted ^ (predicted >> 8)) & (HYBRID_RECENT_ENTRIES - 1)];
    if (filter->valid && filter->line == predicted && state->events - filter->event < 32)
      continue;
    if (!pref_addto_dest_req_queue_set(proc_id, predictor->type, predicted, predictor->hwp_info->id,
                                      step + 1, pc, 0, FALSE))
      break;
    filter->valid = TRUE;
    filter->line = predicted;
    filter->event = state->events;
  }
}


void pref_stridepc_init(HWP* hwp) {
  if (!pref_hwp_enabled(hwp))
    return;
  hwp->hwp_info->enabled = TRUE;

  // One instance per configured training level; each instance's destination
  // comes from its list entry (pref_{dcache,mlc,l1}_prefetchers).
  if (pref_hwp_instance_enabled(hwp, PREF_TRAIN_LEVEL_DCACHE)) {
    HWP_Type dcache_dest = pref_hwp_instance_dest(hwp, PREF_TRAIN_LEVEL_DCACHE);
    stridepc_prefetche_array.stridepc_hwp_core_dcache = (Pref_StridePC*)calloc(NUM_CORES, sizeof(Pref_StridePC));
    for (uns i = 0; i < NUM_CORES; i++)
      stridepc_prefetche_array.stridepc_hwp_core_dcache[i].type = dcache_dest;
    init_stridepc(hwp, stridepc_prefetche_array.stridepc_hwp_core_dcache);
  }
  if (pref_hwp_instance_enabled(hwp, PREF_TRAIN_LEVEL_UMLC)) {
    HWP_Type umlc_dest = pref_hwp_instance_dest(hwp, PREF_TRAIN_LEVEL_UMLC);
    stridepc_prefetche_array.stridepc_hwp_core_umlc = (Pref_StridePC*)calloc(NUM_CORES, sizeof(Pref_StridePC));
    for (uns i = 0; i < NUM_CORES; i++)
      stridepc_prefetche_array.stridepc_hwp_core_umlc[i].type = umlc_dest;
    init_stridepc(hwp, stridepc_prefetche_array.stridepc_hwp_core_umlc);
  }
  if (pref_hwp_instance_enabled(hwp, PREF_TRAIN_LEVEL_UL1)) {
    HWP_Type ul1_dest = pref_hwp_instance_dest(hwp, PREF_TRAIN_LEVEL_UL1);
    stridepc_prefetche_array.stridepc_hwp_core_ul1 = (Pref_StridePC*)calloc(NUM_CORES, sizeof(Pref_StridePC));
    for (uns i = 0; i < NUM_CORES; i++)
      stridepc_prefetche_array.stridepc_hwp_core_ul1[i].type = ul1_dest;
    init_stridepc(hwp, stridepc_prefetche_array.stridepc_hwp_core_ul1);
  }
}

void init_stridepc(HWP* hwp, Pref_StridePC* stridepc_hwp_core) {
  uns8 proc_id;

  for (proc_id = 0; proc_id < NUM_CORES; proc_id++) {
    stridepc_hwp_core[proc_id].hwp_info = hwp->hwp_info;
    if (PREF_STRIDEPC_HYBRID) {
      ASSERTM(proc_id, PREF_STRIDEPC_TRAINNUM >= 1 && PREF_STRIDEPC_TRAINNUM <= 3 &&
              PREF_STRIDEPC_STARTDIS >= 1 && PREF_STRIDEPC_STARTDIS <= 8 &&
              PREF_STRIDEPC_DEGREE >= 1 && PREF_STRIDEPC_DEGREE <= 4,
              "Invalid hybrid predictor parameters\n");
      stridepc_hwp_core[proc_id].hybrid =
          (struct Hybrid_State_Struct*)calloc(1, sizeof(struct Hybrid_State_Struct));
      if (stridepc_hwp_core == stridepc_prefetche_array.stridepc_hwp_core_umlc)
        stridepc_hwp_core[proc_id].hybrid->delta =
            (Hybrid_Delta*)calloc(HYBRID_DELTA_ENTRIES, sizeof(Hybrid_Delta));
      continue;
    }
    stridepc_hwp_core[proc_id].stride_table =
        (StridePC_Table_Entry*)calloc(PREF_STRIDEPC_TABLE_N, sizeof(StridePC_Table_Entry));
  }
}

void pref_stridepc_ul1_hit(uns8 proc_id, Addr lineAddr, Addr loadPC, uns32 global_hist) {
  pref_stridepc_train(&stridepc_prefetche_array.stridepc_hwp_core_ul1[proc_id], proc_id, lineAddr, loadPC, TRUE);
}

void pref_stridepc_ul1_miss(uns8 proc_id, Addr lineAddr, Addr loadPC, uns32 global_hist) {
  pref_stridepc_train(&stridepc_prefetche_array.stridepc_hwp_core_ul1[proc_id], proc_id, lineAddr, loadPC, FALSE);
}

void pref_stridepc_umlc_hit(uns8 proc_id, Addr lineAddr, Addr loadPC, uns32 global_hist) {
  pref_stridepc_train(&stridepc_prefetche_array.stridepc_hwp_core_umlc[proc_id], proc_id, lineAddr, loadPC, TRUE);
}

void pref_stridepc_umlc_miss(uns8 proc_id, Addr lineAddr, Addr loadPC, uns32 global_hist) {
  pref_stridepc_train(&stridepc_prefetche_array.stridepc_hwp_core_umlc[proc_id], proc_id, lineAddr, loadPC, FALSE);
}
/* Dcache (L1D) training: the dl0 dispatcher carries no proc_id. */
void pref_stridepc_dl0_hit(Addr lineAddr, Addr loadPC) {
  pref_stridepc_train(&stridepc_prefetche_array.stridepc_hwp_core_dcache[0], 0, lineAddr, loadPC, TRUE);
}

void pref_stridepc_dl0_miss(Addr lineAddr, Addr loadPC) {
  pref_stridepc_train(&stridepc_prefetche_array.stridepc_hwp_core_dcache[0], 0, lineAddr, loadPC, FALSE);
}

void pref_stridepc_train(Pref_StridePC* stridepc_hwp, uns8 proc_id, Addr lineAddr, Addr loadPC, Flag is_hit) {
  if (PREF_STRIDEPC_HYBRID) {
    hybrid_train(stridepc_hwp, proc_id, lineAddr, loadPC, is_hit);
    return;
  }
  int ii;
  int idx = -1;

  Addr lineIndex = lineAddr >> LOG2(DCACHE_LINE_SIZE);
  StridePC_Table_Entry* entry = NULL;

  int stride;

  if (loadPC == 0) {
    return;  // no point hashing on a null address
  }
  for (ii = 0; ii < PREF_STRIDEPC_TABLE_N; ii++) {
    if (stridepc_hwp->stride_table[ii].load_addr == loadPC && stridepc_hwp->stride_table[ii].valid) {
      idx = ii;
      break;
    }
  }
  if (idx == -1) {
    if (is_hit) {  // ONLY TRAIN on hit
      return;
    }
    for (ii = 0; ii < PREF_STRIDEPC_TABLE_N; ii++) {
      if (!stridepc_hwp->stride_table[ii].valid) {
        idx = ii;
        break;
      }
      if (idx == -1 || (stridepc_hwp->stride_table[idx].last_access < stridepc_hwp->stride_table[ii].last_access)) {
        idx = ii;
      }
    }
    stridepc_hwp->stride_table[idx].trained = FALSE;
    stridepc_hwp->stride_table[idx].valid = TRUE;
    stridepc_hwp->stride_table[idx].stride = 0;
    stridepc_hwp->stride_table[idx].train_num = 0;
    stridepc_hwp->stride_table[idx].pref_sent = 0;
    stridepc_hwp->stride_table[idx].last_addr = (PREF_STRIDEPC_USELOADADDR ? lineAddr : lineIndex);
    stridepc_hwp->stride_table[idx].load_addr = loadPC;
    stridepc_hwp->stride_table[idx].last_access = cycle_count;
    return;
  }

  entry = &stridepc_hwp->stride_table[idx];
  entry->last_access = cycle_count;
  stride = (PREF_STRIDEPC_USELOADADDR ? (lineAddr - entry->last_addr) : (lineIndex - entry->last_addr));

  if (!entry->trained) {
    // Now let's train
    if (stride == 0)
      return;
    if (entry->stride != stride) {
      entry->stride = stride;
      entry->train_num = 1;
    } else {
      entry->train_num++;
    }
    if (entry->train_num == PREF_STRIDEPC_TRAINNUM) {
      entry->trained = TRUE;
      entry->start_index = (PREF_STRIDEPC_USELOADADDR ? lineAddr : lineIndex);
      entry->pref_last_index = entry->start_index + (PREF_STRIDEPC_STARTDIS * entry->stride);
      entry->pref_sent = 0;
    }
  } else {
    Addr pref_index;
    Addr curr_idx = (PREF_STRIDEPC_USELOADADDR ? lineAddr : lineIndex);

    if (entry->pref_sent)
      entry->pref_sent--;

    if ((stride % entry->stride == 0) &&
        (((stride > 0) && (curr_idx >= entry->start_index) && (curr_idx <= entry->pref_last_index)) ||
         ((stride < 0) && (curr_idx <= entry->start_index) && (curr_idx >= entry->pref_last_index)))) {
      // all good. continue sending out prefetches
      for (ii = 0; (ii < PREF_STRIDEPC_DEGREE && entry->pref_sent < PREF_STRIDEPC_DISTANCE); ii++, entry->pref_sent++) {
        pref_index = entry->pref_last_index + entry->stride;

        ASSERT(proc_id, proc_id == (pref_index >> (58 - LOG2(DCACHE_LINE_SIZE))));

        if (!pref_addto_dest_req_queue(
                proc_id, stridepc_hwp->type,
                (PREF_STRIDEPC_USELOADADDR ? (pref_index >> LOG2(DCACHE_LINE_SIZE)) : pref_index),
                stridepc_hwp->hwp_info->id))  // FIXME
          break;

        // q is full
        entry->pref_last_index = pref_index;
      }
    } else {
      // stride has changed...
      // lets retrain
      entry->trained = FALSE;
      entry->train_num = 1;
    }
  }
  entry->last_addr = (PREF_STRIDEPC_USELOADADDR ? lineAddr : lineIndex);
}
