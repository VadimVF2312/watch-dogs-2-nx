/* Shared by lifted_host.c and the generated function table. */
#pragma once
#include "loader.h"
#include "wd2_lift_rt.h"

typedef struct { u32 va; void (*fn)(Wd2Cpu*); } Wd2LiftedFunction;
extern const Wd2LiftedFunction wd2_lifted_functions[];
extern const u32 wd2_lifted_count;
void wd2_call_missing(Wd2Cpu* c, u64 target);
