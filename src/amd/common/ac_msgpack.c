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
   msgpack->mem = UTIL_DYNARRAY_INIT;
   msgpack->offset = 0;
   msgpack->stack_idx = -1;
   UNUSED void *_ = util_dynarray_ensure_cap(&msgpack->mem, MSGPACK_MEM_START_SIZE);
}

void ac_msgpack_destroy(struct ac_msgpack *msgpack)
{
   assert(msgpack->stack_idx == -1);
   util_dynarray_fini(&msgpack->mem);
}

bool ac_msgpack_resize_if_required(struct ac_msgpack *msgpack,
                                   uint32_t data_size)
{
   return util_dynarray_grow_bytes(&msgpack->mem, data_size, 1);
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
      uint8_t *dst = (uint8_t*)msgpack->mem.data + msgpack->offset;
      msgpack->offset += data_size;
      return dst;
   } else {
      return NULL;
   }
}

static void
add_value(struct ac_msgpack *msgpack)
{
   if (msgpack->stack_idx < 0)
      return;
   struct ac_msgpack_stack_entry *entry = &msgpack->stack[msgpack->stack_idx];
   if (!entry->is_fixed_size && entry->is_array) {
      entry->size++;
   } else if (entry->is_fixed_size && !--entry->size) {
      msgpack->stack_idx--;
   }
}

void ac_msgpack_add_fixmap_op(struct ac_msgpack *msgpack, uint32_t n)
{
   uint8_t *dst = grow(msgpack, 1, n, 0xf, 0, 0xffff, -1);
   if (!dst)
      return;

   add_value(msgpack);
   if (n <= 0xf) {
      dst[0] = MSGPACK_FIXMAP_OP | n;
   } else if (n <= 0xffff) {
      dst[0] = MSGPACK_MAP16_OP;
      uint16_t data = util_cpu_to_be16(n);
      memcpy(dst + 1, &data, 2);
   } else {
      dst[0] = MSGPACK_MAP32_OP;
      uint32_t data = util_cpu_to_be32(n);
      memcpy(dst + 1, &data, 4);
   }

   struct ac_msgpack_stack_entry *entry = &msgpack->stack[++msgpack->stack_idx];
   entry->size = n * 2;
   entry->is_array = false;
   entry->is_fixed_size = true;
}

void ac_msgpack_add_fixarray_op(struct ac_msgpack *msgpack, uint32_t n)
{
   uint8_t *dst = grow(msgpack, 1, n, 0xf, 0, 0xffff, -1);
   if (!dst)
      return;

   add_value(msgpack);
   if (n <= 0xf) {
      dst[0] = MSGPACK_FIXARRAY_OP | n;
   } else if (n <= 0xffff) {
      dst[0] = MSGPACK_ARRAY16_OP;
      uint16_t data = util_cpu_to_be16(n);
      memcpy(dst + 1, &data, 2);
   } else {
      dst[0] = MSGPACK_ARRAY32_OP;
      uint32_t data = util_cpu_to_be32(n);
      memcpy(dst + 1, &data, 4);
   }

   struct ac_msgpack_stack_entry *entry = &msgpack->stack[++msgpack->stack_idx];
   entry->size = n;
   entry->is_array = true;
   entry->is_fixed_size = true;
}

void ac_msgpack_add_fixstr(struct ac_msgpack *msgpack, const char *str)
{
   uint32_t n = strlen(str);
   uint8_t *dst = grow(msgpack, 1 + n, n, 0x1f, 0xff, 0xffff, -1);
   if (!dst)
      return;

   add_value(msgpack);
   if (n <= 0x1f) {
      dst[0] = MSGPACK_FIXSTR_OP | n;
      memcpy(dst + 1, str, n);
   } else if (n <= 0xff) {
      dst[0] = MSGPACK_STR8_OP;
      dst[1] = n;
      memcpy(dst + 2, str, n);
   } else if (n <= 0xffff) {
      dst[0] = MSGPACK_STR16_OP;
      uint16_t data = util_cpu_to_be16(n);
      memcpy(dst + 1, &data, 2);
      memcpy(dst + 3, str, n);
   } else {
      dst[0] = MSGPACK_STR32_OP;
      uint32_t data = util_cpu_to_be32(n);
      memcpy(dst + 1, &data, 4);
      memcpy(dst + 5, str, n);
   }
}

void ac_msgpack_add_uint(struct ac_msgpack *msgpack, uint64_t val)
{
   uint8_t *dst = grow(msgpack, 1, val, 0x7f, 0xff, 0xffff, 0xffffffff);
   if (!dst)
      return;

   add_value(msgpack);
   if (val <= 0x7f) {
      dst[0] = val;
   } else if (val <= 0xff) {
      dst[0] = MSGPACK_UINT8_OP;
      dst[1] = val;
   } else if (val <= 0xffff) {
      dst[0] = MSGPACK_UINT16_OP;
      uint16_t data = util_cpu_to_be16(val);
      memcpy(dst + 1, &data, 2);
   } else if (val <= 0xffffffff) {
      dst[0] = MSGPACK_UINT32_OP;
      uint32_t data = util_cpu_to_be32(val);
      memcpy(dst + 1, &data, 4);
   } else {
      dst[0] = MSGPACK_UINT64_OP;
      uint64_t data = util_cpu_to_be64(val);
      memcpy(dst + 1, &data, 8);
   }
}

bool _ac_msgpack_map_push(struct ac_msgpack *msgpack)
{
   uint8_t *dst = grow(msgpack, 1, 0, 0, 0, 0, -1);
   if (!dst)
      return false;

   add_value(msgpack);
   dst[0] = MSGPACK_MAP32_OP;

   struct ac_msgpack_stack_entry *entry = &msgpack->stack[++msgpack->stack_idx];
   entry->dst = dst + 1 - (uint8_t *)msgpack->mem.data;
   entry->size = 0;
   entry->is_array = false;
   entry->is_fixed_size = false;

   return true;
}

void ac_msgpack_key(struct ac_msgpack *msgpack, const char *key)
{
   assert(msgpack->stack_idx >= 0);
   struct ac_msgpack_stack_entry *entry = &msgpack->stack[msgpack->stack_idx];
   assert(!entry->is_array && entry->dst);
   entry->size++;
   ac_msgpack_add_fixstr(msgpack, key);
}

bool _ac_msgpack_array_push(struct ac_msgpack *msgpack)
{
   uint8_t *dst = grow(msgpack, 1, 0, 0, 0, 0, -1);
   if (!dst)
      return false;

   add_value(msgpack);
   dst[0] = MSGPACK_ARRAY32_OP;

   struct ac_msgpack_stack_entry *entry = &msgpack->stack[++msgpack->stack_idx];
   entry->dst = dst + 1 - (uint8_t *)msgpack->mem.data;
   entry->size = 0;
   entry->is_array = true;
   entry->is_fixed_size = false;

   return true;
}

bool _ac_msgpack_pop(struct ac_msgpack *msgpack)
{
   assert(msgpack->stack_idx >= 0);
   struct ac_msgpack_stack_entry *entry = &msgpack->stack[msgpack->stack_idx];
   uint32_t n = util_cpu_to_be32(entry->size);
   memcpy((uint8_t *)msgpack->mem.data + entry->dst, &n, 4);
   msgpack->stack_idx--;

   return false;
}
