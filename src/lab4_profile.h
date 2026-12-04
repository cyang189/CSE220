#ifndef LAB4_PROFILE_H
#define LAB4_PROFILE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void lab4_load(uint64_t pc, uint64_t address);
void lab4_miss(uint64_t pc, int level);
void lab4_reset(uint64_t instructions, uint64_t fetched);
void lab4_finish(uint64_t instructions, uint64_t fetched);
#ifdef __cplusplus
}
#endif
#endif
