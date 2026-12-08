/*
 * Copyright 2021 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef AC_MSGPACK_H
#define AC_MSGPACK_H

#include "util/macros.h"
#include "util/u_dynarray.h"

struct ac_msgpack {
   struct util_dynarray mem;
   uint32_t offset;

   int stack_idx;
   struct ac_msgpack_stack_entry {
      uint32_t dst;
      uint32_t size;
      bool is_array;
      bool is_fixed_size;
   } stack[64];
};

void ac_msgpack_init(struct ac_msgpack *msgpack);
void ac_msgpack_destroy(struct ac_msgpack *msgpack);
bool ac_msgpack_resize_if_required(struct ac_msgpack *msgpack,
                                   uint32_t data_size);
void ac_msgpack_add_fixmap_op(struct ac_msgpack *msgpack, uint32_t n);
void ac_msgpack_add_fixarray_op(struct ac_msgpack *msgpack, uint32_t n);
void ac_msgpack_add_fixstr(struct ac_msgpack *msgpack, const char *str);
void ac_msgpack_add_uint(struct ac_msgpack *msgpack, uint64_t val);

bool _ac_msgpack_map_push(struct ac_msgpack *msgpack);
bool _ac_msgpack_array_push(struct ac_msgpack *msgpack);
bool _ac_msgpack_pop(struct ac_msgpack *msgpack);

#define ac_msgpack_map(msgpack)                                                                    \
   for (bool CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_map_push((msgpack));                    \
        CONCAT2(msgpack_cond, __LINE__);                                                           \
        CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_pop((msgpack)))
#define ac_msgpack_array(msgpack)                                                                  \
   for (bool CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_array_push((msgpack));                  \
        CONCAT2(msgpack_cond, __LINE__);                                                           \
        CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_pop((msgpack)))

void ac_msgpack_key(struct ac_msgpack *msgpack, const char *key);

static inline void ac_msgpack_key_uint(struct ac_msgpack *msgpack, const char *key, uint64_t val)
{
   ac_msgpack_key(msgpack, key);
   ac_msgpack_add_uint(msgpack, val);
}

static inline void ac_msgpack_key_str(struct ac_msgpack *msgpack, const char *key, const char *str)
{
   ac_msgpack_key(msgpack, key);
   ac_msgpack_add_fixstr(msgpack, str);
}

static inline bool _ac_msgpack_key_map(struct ac_msgpack *msgpack, const char *key)
{
   ac_msgpack_key(msgpack, key);
   return _ac_msgpack_map_push(msgpack);
}

static inline bool _ac_msgpack_key_array(struct ac_msgpack *msgpack, const char *key)
{
   ac_msgpack_key(msgpack, key);
   return _ac_msgpack_array_push(msgpack);
}

#define ac_msgpack_key_map(msgpack, key)                                                           \
   for (bool CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_key_map((msgpack), (key));              \
        CONCAT2(msgpack_cond, __LINE__);                                                           \
        CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_pop((msgpack)))
#define ac_msgpack_key_array(msgpack, key)                                                         \
   for (bool CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_key_array((msgpack), (key));            \
        CONCAT2(msgpack_cond, __LINE__);                                                           \
        CONCAT2(msgpack_cond, __LINE__) = _ac_msgpack_pop((msgpack)))

#endif
