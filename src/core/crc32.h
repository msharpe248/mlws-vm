/* crc32.h - the CRC-32 of zlib, PNG and Ethernet. */
#ifndef MLWSVM_CRC32_H
#define MLWSVM_CRC32_H

#include "common.h"

void crc32_init(void); /* fills the tables: before any thread calls crc32 */
uint32_t crc32(const void *data, size_t n);

#endif
