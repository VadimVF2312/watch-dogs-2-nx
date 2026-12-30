#pragma once
#include <stdint.h>

/*
 * libSceSaveData "save data memory": one block of bytes per user that the game reads
 * and writes in pieces. It is kept in memory and in savedata_memory.bin in the user
 * directory. Arguments are the guest structures of the sceSaveData* calls.
 */
int32_t wd2_save_setup(const void* param, void* result);
int32_t wd2_save_get(const void* param);
int32_t wd2_save_set(const void* param);
int32_t wd2_save_sync(void);
