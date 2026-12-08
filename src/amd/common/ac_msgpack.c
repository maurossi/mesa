/*
 * Copyright 2021 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

/**
 * \file ac_msgpack.c
 *
 * This file provides functions to create msgpack formatted data.
 * for msgpack specification refer to
 * github.com/msgpack/msgpack/blob/master/spec.md
 */

#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include "util/u_math.h"
#include "ac_msgpack.h"

#define MSGPACK_MEM_START_SIZE 0x1000
#define MSGPACK_MEM_INC_SIZE 0x1000

#define MSGPACK_FIXMAP_OP 0x80
#define MSGPACK_MAP16_OP 0xde
#define MSGPACK_MAP32_OP 0xdf

#define MSGPACK_FIXARRAY_OP 0x90
#define MSGPACK_ARRAY16_OP 0xdc
#define MSGPACK_ARRAY32_OP 0xdd

#define MSGPACK_FIXSTR_OP 0xa0
#define MSGPACK_STR8_OP 0xd9
#define MSGPACK_STR16_OP 0xda
#define MSGPACK_STR32_OP 0xdb

#define MSGPACK_UINT8_OP 0xcc
#define MSGPACK_UINT16_OP 0xcd
#define MSGPACK_UINT32_OP 0xce
#define MSGPACK_UINT64_OP 0xcf

#define MSGPACK_NIL_OP 0xc0

#define MSGPACK_INT8_OP 0xd0
#define MSGPACK_INT16_OP 0xd1
#define MSGPACK_INT32_OP 0xd2
#define MSGPACK_INT64_OP 0xd3


void ac_msgpack_init(struct ac_msgpack *msgpack)
{
   msgpack->mem = malloc(MSGPACK_MEM_START_SIZE);
   msgpack->mem_size = MSGPACK_MEM_START_SIZE;
   msgpack->offset = 0;
}

void ac_msgpack_destroy(struct ac_msgpack *msgpack)
{
   free(msgpack->mem);
}

int ac_msgpack_resize_if_required(struct ac_msgpack *msgpack,
                                  uint32_t data_size)
{
   if ((msgpack->offset + data_size) > msgpack->mem_size) {
      uint32_t new_mem_size;

      new_mem_size = msgpack->mem_size +
                     MAX2(MSGPACK_MEM_INC_SIZE, data_size);
      msgpack->mem = realloc(msgpack->mem, new_mem_size);
      if (msgpack->mem == NULL)
         return false;

      msgpack->mem_size = new_mem_size;
   }

   return true;
}

static uint8_t *grow(struct ac_msgpack *msgpack, size_t extra, uint64_t val,
                     uint64_t limit0, uint64_t limit1, uint64_t limit2, uint64_t limit4)
{
   size_t data_size = 8 + extra;
   if (limit0 && val <= limit0)
      data_size = 0 + extra;
   else if (limit1 && val <= limit1)
      data_size = 1 + extra;
   else if (limit2 && val <= limit2)
      data_size = 2 + extra;
   else if (limit4 && val <= limit4)
      data_size = 4 + extra;

   if (ac_msgpack_resize_if_required(msgpack, data_size)) {
      uint8_t *dst = msgpack->mem + msgpack->offset;
      msgpack->offset += data_size;
      return dst;
   } else {
      return NULL;
   }
}

void ac_msgpack_add_fixmap_op(struct ac_msgpack *msgpack, uint32_t n)
{
   uint8_t *dst = grow(msgpack, 1, n, 0xf, 0, 0xffff, -1);
   if (!dst)
      return;
   if (n <= 0xf ) {
      dst[0] = MSGPACK_FIXMAP_OP | n;
   } else if (n <= 0xffff) {
      dst[0] = MSGPACK_MAP16_OP;
      *((uint16_t*)&dst[1]) = util_cpu_to_be16(n);
   } else {
      dst[0] = MSGPACK_MAP32_OP;
      *((unsigned int*)&dst[1]) = util_cpu_to_be32(n);
   }
}

void ac_msgpack_add_fixarray_op(struct ac_msgpack *msgpack, uint32_t n)
{
   uint8_t *dst = grow(msgpack, 1, n, 0xf, 0, 0xffff, -1);
   if (!dst)
      return;
   if (n <= 0xf ) {
      dst[0] = MSGPACK_FIXARRAY_OP | n;
   } else if (n <= 0xffff) {
      dst[0] = MSGPACK_ARRAY16_OP;
      *((uint16_t*)&dst[1]) = util_cpu_to_be16(n);
   } else {
      dst[0] = MSGPACK_ARRAY32_OP;
      *((uint32_t*)&dst[1]) = util_cpu_to_be32(n);
   }
}

void ac_msgpack_add_fixstr(struct ac_msgpack *msgpack, const char *str)
{
   uint32_t n = strlen(str);
   uint8_t *dst = grow(msgpack, 1 + n, n, 0x1f, 0xff, 0xffff, -1);
   if (!dst)
      return;

   if (n <= 0x1f) {
      dst[0] = MSGPACK_FIXSTR_OP | n;
      memcpy(dst + 1, str, n);
   } else if (n <= 0xff) {
      dst[0] = MSGPACK_STR8_OP;
      dst[1] = n;
      memcpy(dst + 2, str, n);
   } else if (n <= 0xffff) {
      dst[0] = MSGPACK_STR16_OP;
      *((uint16_t*)&dst[1]) = util_cpu_to_be16(n);
      memcpy(dst + 3, str, n);
   } else {
      dst[0] = MSGPACK_STR32_OP;
      *((uint32_t*)&dst[1]) = util_cpu_to_be32(n);
      memcpy(dst + 5, str, n);
   }
}

void ac_msgpack_add_uint(struct ac_msgpack *msgpack, uint64_t val)
{
   uint8_t *dst = grow(msgpack, 1, val, 0x7f, 0xff, 0xffff, 0xffffffff);
   if (!dst)
      return;

   if (val <= 0x7f) {
      dst[0] = val;
   } else if (val <= 0xff) {
      dst[0] = MSGPACK_UINT8_OP;
      dst[1] = val;
   } else if (val <= 0xffff) {
      dst[0] = MSGPACK_UINT16_OP;
      *((uint16_t*)&dst[1]) = util_cpu_to_be16(val);
   } else if (val <= 0xffffffff) {
      dst[0] = MSGPACK_UINT32_OP;
      *((uint32_t*)&dst[1]) = util_cpu_to_be32(val);
   } else {
      dst[0] = MSGPACK_UINT64_OP;
      *((uint64_t*)&dst[1]) = util_cpu_to_be64(val);
   }
}
