/* The MIT License

   Copyright (c) 2008, 2009, 2011 by Attractive Chaos <attractor@live.co.uk>

   Permission is hereby granted, free of charge, to any person obtaining
   a copy of this software and associated documentation files (the
   "Software"), to deal in the Software without restriction, including
   without limitation the rights to use, copy, modify, merge, publish,
   distribute, sublicense, and/or sell copies of the Software, and to
   permit persons to whom the Software is furnished to do so, subject to
   the following conditions:

   The above copyright notice and this permission notice shall be
   included in all copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
   EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
   BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
   ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
   CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
   SOFTWARE.
*/

/*
  An example:

#include "khash.h"
KHASH_MAP_INIT_INT(32, char)
int main() {
    int ret, is_missing;
    khiter_t k;
    khash_t(32) *h = kh_init(32);
    k = kh_put(32, h, 5, &ret);
    kh_value(h, k) = 10;
    k = kh_get(32, h, 10);
    is_missing = (k == kh_end(h));
    k = kh_get(32, h, 5);
    kh_del(32, h, k);
    for (k = kh_begin(h); k != kh_end(h); ++k)
        if (kh_exist(h, k)) kh_value(h, k) = 1;
    kh_destroy(32, h);
    return 0;
}
*/

/*
  2013-05-02 (0.2.8):

    * Use quadratic probing. When the capacity is power of 2, stepping function
      i*(i+1)/2 guarantees to traverse each bucket. It is better than double
      hashing on cache performance and is more robust than linear probing.

      In theory, double hashing should be more robust than quadratic probing.
      However, my implementation is probably not for large hash tables, because
      the second hash function is closely tied to the first hash function,
      which reduce the effectiveness of double hashing.

    Reference: http://research.cs.vt.edu/AVresearch/hashing/quadratic.php

  2011-12-29 (0.2.7):

    * Minor code clean up; no actual effect.

  2011-09-16 (0.2.6):

    * The capacity is a power of 2. This seems to dramatically improve the
      speed for simple keys. Thank Zilong Tan for the suggestion. Reference:

       - http://code.google.com/p/ulib/
       - http://nothings.org/computer/judy/

    * Allow to optionally use linear probing which usually has better
      performance for random input. Double hashing is still the default as it
      is more robust to certain non-random input.

    * Added Wang's integer hash function (not used by default). This hash
      function is more robust to certain non-random input.

  2011-02-14 (0.2.5):

    * Allow to declare global functions.

  2009-09-26 (0.2.4):

    * Improve portability

  2008-09-19 (0.2.3):

    * Corrected the example
    * Improved interfaces

  2008-09-11 (0.2.2):

    * Improved speed a little in kh_put()

  2008-09-10 (0.2.1):

    * Added kh_clear()
    * Fixed a compiling error

  2008-09-02 (0.2.0):

    * Changed to token concatenation which increases flexibility.

  2008-08-31 (0.1.2):

    * Fixed a bug in kh_get(), which has not been tested previously.

  2008-08-31 (0.1.1):

    * Added destructor
*/


#ifndef __AC_KHASH_H
#define __AC_KHASH_H

/*!
  @header

  Generic hash table library.
 */

#include "../../perf/public/perf.h"
#include "../../perf/public/mem.h"

#define AC_VERSION_KHASH_H "0.2.8"

#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* compiler specific configuration */

#if UINT_MAX == 0xffffffffu
typedef unsigned int khint32_t;
#elif ULONG_MAX == 0xffffffffu
typedef unsigned long khint32_t;
#endif

#if ULONG_MAX == ULLONG_MAX
typedef unsigned long khint64_t;
#else
typedef unsigned long long khint64_t;
#endif

#ifndef kh_inline
#ifdef _MSC_VER
#define kh_inline __inline
#else
#define kh_inline inline
#endif
#endif /* kh_inline */

#ifndef klib_unused
#if (defined __clang__ && __clang_major__ >= 3) || (defined __GNUC__ && __GNUC__ >= 3)
#define klib_unused __attribute__ ((__unused__))
#else
#define klib_unused
#endif
#endif /* klib_unused */

typedef khint32_t khint_t;
typedef khint_t khiter_t;

#define __ac_isempty(flag, i)           ((flag[i>>4]>>((i&0xfU)<<1))&2)
#define __ac_isdel(flag, i)             ((flag[i>>4]>>((i&0xfU)<<1))&1)
#define __ac_iseither(flag, i)          ((flag[i>>4]>>((i&0xfU)<<1))&3)
#define __ac_set_isdel_false(flag, i)   (flag[i>>4]&=~(1ul<<((i&0xfU)<<1)))
#define __ac_set_isempty_false(flag, i) (flag[i>>4]&=~(2ul<<((i&0xfU)<<1)))
#define __ac_set_isboth_false(flag, i)  (flag[i>>4]&=~(3ul<<((i&0xfU)<<1)))
#define __ac_set_isdel_true(flag, i)    (flag[i>>4]|=1ul<<((i&0xfU)<<1))

#define __ac_fsize(m) ((m) < 16? 1 : (m)>>4)

#ifndef kroundup32
#define kroundup32(x) (--(x), (x)|=(x)>>1, (x)|=(x)>>2, (x)|=(x)>>4, (x)|=(x)>>8, (x)|=(x)>>16, ++(x))
#endif

#ifndef kcalloc
#define kcalloc(N,Z) PF_CALLOC(N,Z)
#endif
#ifndef kmalloc
#define kmalloc(Z) PF_MALLOC(Z)
#endif
#ifndef krealloc
#define krealloc(P,Z) PF_REALLOC(P,Z)
#endif
#ifndef kfree
#define kfree(P) PF_FREE(P)
#endif
#ifndef kmemcpy
#define kmemcpy(D, S, N) memcpy(D, S, N)
#endif

static const double __ac_HASH_UPPER = 0.77;

#define __KHASH_TYPE(name, khkey_t, khval_t)                                                    \
    typedef struct kh_##name##_s {                                                              \
        khint_t n_buckets, size, n_occupied, upper_bound;                                       \
        khint32_t *flags;                                                                       \
        khkey_t *keys;                                                                          \
        khval_t *vals;                                                                          \
    } kh_##name##_t;

#define __KHASH_PROTOTYPES(name, khkey_t, khval_t)                                              \
    extern kh_##name##_t *kh_init_##name(void);                                                 \
    extern void           kh_destroy_##name(kh_##name##_t *h);                                  \
    extern void           kh_clear_##name(kh_##name##_t *h);                                    \
    extern khint_t        kh_get_##name(const kh_##name##_t *h, khkey_t key);                   \
    extern int            kh_resize_##name(kh_##name##_t *h, khint_t new_n_buckets);            \
    extern khint_t        kh_put_##name(kh_##name##_t *h, khkey_t key, int *ret);               \
    extern void           kh_del_##name(kh_##name##_t *h, khint_t x);                           \
    extern kh_##name##_t *kh_copy_##name(kh_##name##_t *h);                                     \
    extern kh_##name##_t *kh_copy_into_##name(kh_##name##_t *h, kh_##name##_t *dst);

#define __KHASH_IMPL(name, SCOPE, khkey_t, khval_t, kh_is_map, __hash_func, __hash_equal)       \
                                                                                                \
    SCOPE kh_##name##_t *kh_init_##name(void) {                                                 \
        return (kh_##name##_t*)kcalloc(1, sizeof(kh_##name##_t));                               \
    }                                                                                           \
                                                                                                \
    SCOPE void kh_destroy_##name(kh_##name##_t *h)                                              \
    {                                                                                           \
        if (h) {                                                                                \
            kfree(h->keys); kfree(h->flags);                                            \
            kfree(h->vals);                                                             \
            kfree(h);                                                                           \
        }                                                                                       \
    }                                                                                           \
                                                                                                \
    SCOPE void kh_clear_##name(kh_##name##_t *h)                                                \
    {                                                                                           \
        if (h && h->flags) {                                                                    \
            memset(h->flags, 0xaa, __ac_fsize(h->n_buckets) * sizeof(khint32_t));               \
            h->size = h->n_occupied = 0;                                                        \
        }                                                                                       \
    }                                                                                           \
                                                                                                \
    SCOPE khint_t kh_get_##name(const kh_##name##_t *h, khkey_t key)                            \
    {                                                                                           \
        if (h->n_buckets) {                                                                     \
            khint_t k, i, last, mask, step = 0;                                                 \
            mask = h->n_buckets - 1;                                                            \
            k = __hash_func(key); i = k & mask;                                                 \
            last = i;                                                                           \
            while (!__ac_isempty(h->flags, i) && (__ac_isdel(h->flags, i)                       \
                || !__hash_equal(h->keys[i], key))) {                                           \
                i = (i + (++step)) & mask;                                                      \
                if (i == last)                                                                  \
                    return h->n_buckets;                                                        \
            }                                                                                   \
            return __ac_iseither(h->flags, i)? h->n_buckets : i;                                \
        } else return 0;                                                                        \
    }                                                                                           \
                                                                                                \
    SCOPE int kh_resize_##name(kh_##name##_t *h, khint_t new_n_buckets)                         \
    {                                                                                           \
      PERF_CONT_ENTER();                                                                        \
      /* This function uses 0.25*n_buckets bytes of working space instead of */                 \
      /* [sizeof(key_t+val_t)+.25]*n_buckets. */                                                \
        khint32_t *new_flags = 0;                                                               \
        khint_t j = 1;                                                                          \
        {                                                                                       \
            kroundup32(new_n_buckets);                                                          \
            if (new_n_buckets < 4)                                                              \
                new_n_buckets = 4;                                                              \
            if (h->size >= (khint_t)(new_n_buckets * __ac_HASH_UPPER + 0.5))                    \
                j = 0; /* requested size is too small */                                        \
            else { /* hash table size to be changed (shrink or expand); rehash */               \
                new_flags = (khint32_t*)kmalloc(__ac_fsize(new_n_buckets) * sizeof(khint32_t)); \
                if (!new_flags)                                                                 \
                    PERF_CONT_RETURN(-1);                                                       \
                memset(new_flags, 0xaa, __ac_fsize(new_n_buckets) * sizeof(khint32_t));         \
                if (h->n_buckets < new_n_buckets) { /* expand */                                \
                    khkey_t *new_keys = (khkey_t*)krealloc((void *)h->keys,                     \
                        new_n_buckets * sizeof(khkey_t));                                       \
                    if (!new_keys) {                                                            \
                        kfree(new_flags);                                                       \
                        PERF_CONT_RETURN(-1);                                                   \
                    }                                                                           \
                    h->keys = new_keys;                                                         \
                    if (kh_is_map) {                                                            \
                        khval_t *new_vals = (khval_t*)krealloc((void *)h->vals,                 \
                            new_n_buckets * sizeof(khval_t));                                   \
                        if (!new_vals) {                                                        \
                            kfree(new_flags);                                                   \
                            PERF_CONT_RETURN(-1);                                               \
                        }                                                                       \
                        h->vals = new_vals;                                                     \
                    }                                                                           \
                } /* otherwise shrink */                                                        \
            }                                                                                   \
        }                                                                                       \
        if (j) { /* rehashing is needed */                                                      \
            for (j = 0; j != h->n_buckets; ++j) {                                               \
                if (__ac_iseither(h->flags, j) == 0) {                                          \
                    khkey_t key = h->keys[j];                                                   \
                    khval_t val;                                                                \
                    khint_t new_mask;                                                           \
                    new_mask = new_n_buckets - 1;                                               \
                    if (kh_is_map)                                                              \
                        val = h->vals[j];                                                       \
                    __ac_set_isdel_true(h->flags, j);                                           \
                    while (1) { /* kick-out process; sort of like in Cuckoo hashing */          \
                        khint_t k, i, step = 0;                                                 \
                        k = __hash_func(key);                                                   \
                        i = k & new_mask;                                                       \
                        while (!__ac_isempty(new_flags, i))                                     \
                            i = (i + (++step)) & new_mask;                                      \
                        __ac_set_isempty_false(new_flags, i);                                   \
                        if (i < h->n_buckets && __ac_iseither(h->flags, i) == 0) {              \
                            /* kick out the existing element */                                 \
                            khkey_t tmp = h->keys[i];                                           \
                            h->keys[i] = key;                                                   \
                            key = tmp;                                                          \
                            if (kh_is_map) {                                                    \
                                khval_t tmp = h->vals[i];                                       \
                                h->vals[i] = val;                                               \
                                val = tmp;                                                      \
                            }                                                                   \
                            /* mark it as deleted in the old hash table */                      \
                            __ac_set_isdel_true(h->flags, i);                                   \
                        } else { /* write the element and jump out of the loop */               \
                            h->keys[i] = key;                                                   \
                            if (kh_is_map) h->vals[i] = val;                                    \
                            break;                                                              \
                        }                                                                       \
                    }                                                                           \
                }                                                                               \
            }                                                                                   \
            if (h->n_buckets > new_n_buckets) { /* shrink the hash table */                     \
                h->keys = (khkey_t*)krealloc((void *)h->keys, new_n_buckets * sizeof(khkey_t)); \
                if (kh_is_map) h->vals = (khval_t*)krealloc((void *)h->vals,                    \
                    new_n_buckets * sizeof(khval_t));                                           \
            }                                                                                   \
            kfree(h->flags); /* free the working space */                                       \
            h->flags = new_flags;                                                               \
            h->n_buckets = new_n_buckets;                                                       \
            h->n_occupied = h->size;                                                            \
            h->upper_bound = (khint_t)(h->n_buckets * __ac_HASH_UPPER + 0.5);                   \
        }                                                                                       \
        PERF_CONT_RETURN(0);                                                                    \
    }                                                                                           \
                                                                                                \
    SCOPE khint_t kh_put_##name(kh_##name##_t *h, khkey_t key, int *ret)                        \
    {                                                                                           \
        khint_t x;                                                                              \
        if (h->n_occupied >= h->upper_bound) { /* update the hash table */                      \
            if (h->n_buckets > (h->size<<1)) { /* clear "deleted" elements */                   \
                if (kh_resize_##name(h, h->n_buckets - 1) < 0) {                                \
                    *ret = -1;                                                                  \
                    return h->n_buckets;                                                        \
                }                                                                               \
            } else if (kh_resize_##name(h, h->n_buckets + 1) < 0) { /* expand the hash table */ \
                *ret = -1;                                                                      \
                return h->n_buckets;                                                            \
            }                                                                                   \
        }                                                                                       \
                                                                                                \
        khint_t k, i, site, last, mask = h->n_buckets - 1, step = 0;                            \
        x = site = h->n_buckets;                                                                \
        k = __hash_func(key);                                                                   \
        i = k & mask;                                                                           \
        if (__ac_isempty(h->flags, i))                                                          \
            x = i; /* for speed up */                                                           \
        else {                                                                                  \
            last = i;                                                                           \
            while (!__ac_isempty(h->flags, i) && (__ac_isdel(h->flags, i)                       \
                || !__hash_equal(h->keys[i], key))) {                                           \
                                                                                                \
                if (__ac_isdel(h->flags, i))                                                    \
                    site = i;                                                                   \
                i = (i + (++step)) & mask;                                                      \
                if (i == last) {                                                                \
                    x = site;                                                                   \
                    break;                                                                      \
                }                                                                               \
            }                                                                                   \
            if (x == h->n_buckets) {                                                            \
                if (__ac_isempty(h->flags, i) && site != h->n_buckets)                          \
                    x = site;                                                                   \
                else                                                                            \
                    x = i;                                                                      \
            }                                                                                   \
        }                                                                                       \
                                                                                                \
        if (__ac_isempty(h->flags, x)) { /* not present at all */                               \
            h->keys[x] = key;                                                                   \
            __ac_set_isboth_false(h->flags, x);                                                 \
            ++h->size; ++h->n_occupied;                                                         \
            *ret = 1;                                                                           \
        } else if (__ac_isdel(h->flags, x)) { /* deleted */                                     \
            h->keys[x] = key;                                                                   \
            __ac_set_isboth_false(h->flags, x);                                                 \
            ++h->size;                                                                          \
            *ret = 2;                                                                           \
        } else                                                                                  \
            *ret = 0; /* Don't touch h->keys[x] if present and not deleted */                   \
        return x;                                                                               \
    }                                                                                           \
                                                                                                \
    SCOPE void kh_del_##name(kh_##name##_t *h, khint_t x)                                       \
    {                                                                                           \
        if (x != h->n_buckets && !__ac_iseither(h->flags, x)) {                                 \
            __ac_set_isdel_true(h->flags, x);                                                   \
            --h->size;                                                                          \
        }                                                                                       \
    }                                                                                           \
                                                                                                \
    SCOPE kh_##name##_t *kh_copy_##name(kh_##name##_t *h)                                       \
    {                                                                                           \
        kh_##name##_t *ret = kmalloc(sizeof(*h));                                               \
        if(!ret)                                                                                \
            return NULL;                                                                        \
        *ret = *h;                                                                              \
        if(h->n_buckets == 0)                                                                   \
            return ret;                                                                         \
        ret->flags = (khint32_t*)kmalloc(__ac_fsize(h->n_buckets) * sizeof(khint32_t));         \
        ret->keys = (khkey_t*)kmalloc(h->n_buckets * sizeof(khkey_t));                          \
        if(!ret->flags || !ret->keys) {                                                         \
            goto fail_keys;                                                                     \
        }                                                                                       \
        kmemcpy(ret->flags, h->flags, __ac_fsize(h->n_buckets) * sizeof(khint32_t));            \
        kmemcpy(ret->keys, h->keys, h->n_buckets * sizeof(khkey_t));                            \
        if(h->vals) {                                                                           \
            ret->vals = (khval_t*)kmalloc(h->n_buckets * sizeof(khval_t));                      \
            if(!ret->vals)                                                                      \
                goto fail_vals;                                                                 \
            kmemcpy(ret->vals, h->vals, h->n_buckets * sizeof(khval_t));                        \
        }                                                                                       \
        return ret;                                                                             \
    fail_vals:                                                                                  \
        kfree(ret->vals);                                                                       \
    fail_keys:                                                                                  \
        kfree(ret->flags);                                                                      \
        kfree(ret->keys);                                                                       \
        kfree(ret);                                                                             \
        return NULL;                                                                            \
    }                                                                                           \
                                                                                                \
    SCOPE kh_##name##_t *kh_copy_into_##name(kh_##name##_t *h, kh_##name##_t *dst)              \
    {                                                                                           \
        if(!dst)                                                                                \
            return kh_copy_##name(h);                                                           \
        if(dst->n_buckets != h->n_buckets) {                                                    \
            kfree(dst->flags);                                                                  \
            kfree(dst->keys);                                                                   \
            kfree(dst->vals);                                                                   \
            dst->flags = NULL; dst->keys = NULL; dst->vals = NULL;                              \
            dst->n_buckets = 0;                                                                 \
            if(h->n_buckets > 0) {                                                              \
                dst->flags = (khint32_t*)kmalloc(__ac_fsize(h->n_buckets) * sizeof(khint32_t)); \
                dst->keys = (khkey_t*)kmalloc(h->n_buckets * sizeof(khkey_t));                  \
                dst->vals = h->vals ? (khval_t*)kmalloc(h->n_buckets * sizeof(khval_t)) : NULL; \
                if(!dst->flags || !dst->keys || (h->vals && !dst->vals)) {                      \
                    kfree(dst->flags);                                                          \
                    kfree(dst->keys);                                                           \
                    kfree(dst->vals);                                                           \
                    kfree(dst);                                                                 \
                    return NULL;                                                                \
                }                                                                               \
                dst->n_buckets = h->n_buckets;                                                  \
            }                                                                                   \
        }                                                                                       \
        dst->size = h->size;                                                                    \
        dst->n_occupied = h->n_occupied;                                                        \
        dst->upper_bound = h->upper_bound;                                                      \
        if(h->n_buckets > 0) {                                                                  \
            kmemcpy(dst->flags, h->flags, __ac_fsize(h->n_buckets) * sizeof(khint32_t));        \
            kmemcpy(dst->keys, h->keys, h->n_buckets * sizeof(khkey_t));                        \
            if(h->vals)                                                                         \
                kmemcpy(dst->vals, h->vals, h->n_buckets * sizeof(khval_t));                    \
        }                                                                                       \
        return dst;                                                                             \
    }

#define KHASH_DECLARE(name, khkey_t, khval_t)                                                   \
    __KHASH_TYPE(name, khkey_t, khval_t)                                                        \
    __KHASH_PROTOTYPES(name, khkey_t, khval_t)

#define KHASH_INIT2(name, SCOPE, khkey_t, khval_t, kh_is_map, __hash_func, __hash_equal)        \
    __KHASH_TYPE(name, khkey_t, khval_t)                                                        \
    __KHASH_IMPL(name, SCOPE, khkey_t, khval_t, kh_is_map, __hash_func, __hash_equal)

#define KHASH_INIT(name, khkey_t, khval_t, kh_is_map, __hash_func, __hash_equal)                \
    KHASH_INIT2(name, static kh_inline klib_unused, khkey_t, khval_t, kh_is_map,                \
                __hash_func, __hash_equal)

/* --- BEGIN OF HASH FUNCTIONS --- */

/*! @function
  @abstract     Integer hash function
  @param  key   The integer [khint32_t]
  @return       The hash value [khint_t]
 */
#define kh_int_hash_func(key) (khint32_t)(key)
/*! @function
  @abstract     Integer comparison function
 */
#define kh_int_hash_equal(a, b) ((a) == (b))
/*! @function
  @abstract     64-bit integer hash function
  @param  key   The integer [khint64_t]
  @return       The hash value [khint_t]
 */
#define kh_int64_hash_func(key) (khint32_t)((key)>>33^(key)^(key)<<11)
/*! @function
  @abstract     64-bit integer comparison function
 */
#define kh_int64_hash_equal(a, b) ((a) == (b))
/*! @function
  @abstract     const char* hash function
  @param  s     Pointer to a null terminated string
  @return       The hash value
 */
static kh_inline khint_t __ac_X31_hash_string(const char *s)
{
    khint_t h = (khint_t)*s;
    if (h) for (++s ; *s; ++s) h = (h << 5) - h + (khint_t)*s;
    return h;
}
/*! @function
  @abstract     Another interface to const char* hash function
  @param  key   Pointer to a null terminated string [const char*]
  @return       The hash value [khint_t]
 */
#define kh_str_hash_func(key) __ac_X31_hash_string(key)
/*! @function
  @abstract     Const char* comparison function
 */
#define kh_str_hash_equal(a, b) (strcmp(a, b) == 0)

static kh_inline khint_t __ac_Wang_hash(khint_t key)
{
    key += ~(key << 15);
    key ^=  (key >> 10);
    key +=  (key << 3);
    key ^=  (key >> 6);
    key += ~(key << 11);
    key ^=  (key >> 16);
    return key;
}
#define kh_int_hash_func2(key) __ac_Wang_hash((khint_t)key)

/* --- END OF HASH FUNCTIONS --- */

/* Other convenient macros... */

/*!
  @abstract Type of the hash table.
  @param  name  Name of the hash table [symbol]
 */
#define khash_t(name) kh_##name##_t

/*! @function
  @abstract     Initiate a hash table.
  @param  name  Name of the hash table [symbol]
  @return       Pointer to the hash table [khash_t(name)*]
 */
#define kh_init(name) kh_init_##name()

/*! @function
  @abstract     Destroy a hash table.
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
 */
#define kh_destroy(name, ...)                           \
    do{                                                 \
        kh_destroy_##name(__VA_ARGS__);                 \
        __VA_ARGS__ = (void*)((uintptr_t)0xDEADBEEF);   \
    }while(0)

/*! @function
  @abstract     Reset a hash table without deallocating memory.
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
 */
#define kh_clear(name, h) kh_clear_##name(h)

/*! @function
  @abstract     Resize a hash table.
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  s     New size [khint_t]
 */
#define kh_resize(name, h, s) kh_resize_##name(h, s)

/*! @function
  @abstract     Insert a key to the hash table.
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  k     Key [type of keys]
  @param  r     Extra return code: -1 if the operation failed;
                0 if the key is present in the hash table;
                1 if the bucket is empty (never used); 2 if the element in
                the bucket has been deleted [int*]
  @return       Iterator to the inserted element [khint_t]
 */
#define kh_put(name, h, k, r) kh_put_##name(h, k, r)

/*! @function
  @abstract     Retrieve a key from the hash table.
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  k     Key [type of keys]
  @return       Iterator to the found element, or kh_end(h) if the element is absent [khint_t]
 */
#define kh_get(name, h, k) kh_get_##name(h, k)

/*! @function
  @abstract     Remove a key from the hash table.
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  k     Iterator to the element to be deleted [khint_t]
 */
#define kh_del(name, h, k) kh_del_##name(h, k)

/*! @function
  @abstract     Test whether a bucket contains data.
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  x     Iterator to the bucket [khint_t]
  @return       1 if containing data; 0 otherwise [int]
 */
#define kh_exist(h, x) (!__ac_iseither((h)->flags, (x)))

/*! @function
  @abstract     Get key given an iterator
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  x     Iterator to the bucket [khint_t]
  @return       Key [type of keys]
 */
#define kh_key(h, x) ((h)->keys[x])

/*! @function
  @abstract     Get value given an iterator
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  x     Iterator to the bucket [khint_t]
  @return       Value [type of values]
  @discussion   For hash sets, calling this results in segfault.
 */
#define kh_val(h, x) ((h)->vals[x])

/*! @function
  @abstract     Alias of kh_val()
 */
#define kh_value(h, x) ((h)->vals[x])

/*! @function
  @abstract     Get the start iterator
  @param  h     Pointer to the hash table [khash_t(name)*]
  @return       The start iterator [khint_t]
 */
#define kh_begin(h) (khint_t)(0)

/*! @function
  @abstract     Get the end iterator
  @param  h     Pointer to the hash table [khash_t(name)*]
  @return       The end iterator [khint_t]
 */
#define kh_end(h) ((h)->n_buckets)

/*! @function
  @abstract     Get the number of elements in the hash table
  @param  h     Pointer to the hash table [khash_t(name)*]
  @return       Number of elements in the hash table [khint_t]
 */
#define kh_size(h) ((h)->size)

/*! @function
  @abstract     Get the number of buckets in the hash table
  @param  h     Pointer to the hash table [khash_t(name)*]
  @return       Number of buckets in the hash table [khint_t]
 */
#define kh_n_buckets(h) ((h)->n_buckets)

/*! @function
  @abstract     Iterate over the entries in the hash table
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  kvar  Variable to which key will be assigned
  @param  vvar  Variable to which value will be assigned
  @param  ...   Block of code to execute
 */
#define kh_foreach(h, kvar, vvar, ...) { khint_t __i;       \
    for (__i = kh_begin(h); __i != kh_end(h); ++__i) {      \
        if (!kh_exist(h,__i)) continue;                     \
        (kvar) = kh_key(h,__i);                             \
        (vvar) = kh_val(h,__i);                             \
        __VA_ARGS__;                                        \
    } }

/*! @function
  @abstract     Iterate over the values in the hash table
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  vvar  Variable to which value will be assigned
  @param  ...   Block of code to execute
 */
#define kh_foreach_value(h, vvar, ...) { khint_t __i;       \
    for (__i = kh_begin(h); __i != kh_end(h); ++__i) {      \
        if (!kh_exist(h,__i)) continue;                     \
        (vvar) = kh_val(h,__i);                             \
        __VA_ARGS__;                                        \
    } }

#define kh_foreach_ptr(h, pvar, ...) { khint_t __i;         \
    for (__i = kh_begin(h); __i != kh_end(h); ++__i) {      \
        if (!kh_exist(h,__i)) continue;                     \
        (pvar) = &kh_val(h,__i);                            \
        __VA_ARGS__;                                        \
    } }

#define kh_foreach_val_ptr(h, kvar, pvar, ...) { khint_t __i; \
    for (__i = kh_begin(h); __i != kh_end(h); ++__i) {      \
        if (!kh_exist(h,__i)) continue;                     \
        (kvar) = kh_key(h,__i);                             \
        (pvar) = &kh_val(h,__i);                            \
        __VA_ARGS__;                                        \
    } }

/*! @function
  @abstract     Iterate over the keys in the hash table
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  kvar  Variable to which key will be assigned
  @param  ...   Block of code to execute
 */
#define kh_foreach_key(h, kvar, ...) { khint_t __i;         \
    for (__i = kh_begin(h); __i != kh_end(h); ++__i) {      \
        if (!kh_exist(h,__i)) continue;                     \
        (kvar) = kh_key(h,__i);                             \
        __VA_ARGS__;                                        \
    } }

/*! @function
  @abstract     Return a deep copy of the hashtable
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
  @return       The copy of h, or NULL
 */
#define kh_copy(name, h) kh_copy_##name(h)

/*! @function
  @abstract     Deep-copy the hashtable into 'dst', reusing its buffers when the
                bucket counts match; 'dst' may be NULL to allocate a fresh copy
  @param  name  Name of the hash table [symbol]
  @param  h     Pointer to the hash table [khash_t(name)*]
  @param  dst   Destination table from a previous copy, or NULL
  @return       The filled destination, or NULL (dst is consumed on failure)
 */
#define kh_copy_into(name, h, dst) kh_copy_into_##name(h, dst)

/* More conenient interfaces */

/*! @function
  @abstract     Instantiate a hash set containing integer keys
  @param  name  Name of the hash table [symbol]
 */
#define KHASH_SET_INIT_INT(name)                                        \
    KHASH_INIT(name, khint32_t, char, 0, kh_int_hash_func, kh_int_hash_equal)

/*! @function
  @abstract     Instantiate a hash map containing integer keys
  @param  name  Name of the hash table [symbol]
  @param  khval_t  Type of values [type]
 */
#define KHASH_MAP_INIT_INT(name, khval_t)                               \
    KHASH_INIT(name, khint32_t, khval_t, 1, kh_int_hash_func, kh_int_hash_equal)

/* A map keyed by entity uid: laid out and walked as KHASH_MAP_INIT_INT's,
 * with each uid's bucket also kept by uid, so that a look up is one read in
 * place of a probe. Uids are handed out in turn, and those of the entities of
 * one kind collide much under the identity hash. A uid past the most kept,
 * and any in a copy, is probed for as in a plain table.
 */
#define KH_UID_NONE         (0xffffffffu)
#define KH_UID_MAX_SLOTS    (1u << 22)

#define __KHASH_UID_TYPE(name, khval_t)                                                         \
    typedef struct kh_##name##_s {                                                              \
        khint_t n_buckets, size, n_occupied, upper_bound;                                       \
        khint32_t *flags;                                                                       \
        khint32_t *keys;                                                                        \
        khval_t *vals;                                                                          \
        khint32_t *slots;                                                                       \
        khint_t nslots;                                                                         \
        int slots_off;                                                                          \
    } kh_##name##_t;                                                                            \
    typedef kh_##name##_t kh_##name##_base_t;

#define __KHASH_UID_IMPL(name, SCOPE, khval_t)                                                  \
    __KHASH_IMPL(name##_base, SCOPE, khint32_t, khval_t, 1, kh_int_hash_func, kh_int_hash_equal) \
                                                                                                \
    SCOPE void kh_slots_off_##name(kh_##name##_t *h)                                            \
    {                                                                                           \
        PF_FREE(h->slots);                                                                      \
        h->slots = NULL;                                                                        \
        h->nslots = 0;                                                                          \
        h->slots_off = 1;                                                                       \
    }                                                                                           \
                                                                                                \
    SCOPE void kh_slot_note_##name(kh_##name##_t *h, khint32_t key, khint_t x)                  \
    {                                                                                           \
        if (h->slots_off || key >= KH_UID_MAX_SLOTS)                                            \
            return;                                                                             \
        if (key >= h->nslots) {                                                                 \
            khint_t n = h->nslots * 2;                                                          \
            if (n <= key) n = key + 1;                                                          \
            if (n < 1024) n = 1024;                                                             \
            if (n > KH_UID_MAX_SLOTS) n = KH_UID_MAX_SLOTS;                                     \
            khint32_t *slots = (khint32_t*)PF_REALLOC(h->slots, n * sizeof(khint32_t));         \
            if (!slots) {                                                                       \
                kh_slots_off_##name(h);                                                         \
                return;                                                                         \
            }                                                                                   \
            memset(slots + h->nslots, 0xff, (n - h->nslots) * sizeof(khint32_t));               \
            h->slots = slots;                                                                   \
            h->nslots = n;                                                                      \
        }                                                                                       \
        h->slots[key] = x;                                                                      \
    }                                                                                           \
                                                                                                \
    SCOPE void kh_slots_rebuild_##name(kh_##name##_t *h)                                        \
    {                                                                                           \
        for (khint_t j = 0; j != h->n_buckets; ++j) {                                           \
            if (!__ac_iseither(h->flags, j))                                                    \
                kh_slot_note_##name(h, h->keys[j], j);                                          \
        }                                                                                       \
    }                                                                                           \
                                                                                                \
    SCOPE kh_##name##_t *kh_init_##name(void)                                                   \
    {                                                                                           \
        return kh_init_##name##_base();                                                         \
    }                                                                                           \
                                                                                                \
    SCOPE void kh_destroy_##name(kh_##name##_t *h)                                              \
    {                                                                                           \
        if (h)                                                                                  \
            PF_FREE(h->slots);                                                                  \
        kh_destroy_##name##_base(h);                                                            \
    }                                                                                           \
                                                                                                \
    /* The room for the uids is kept, for a table cleared and filled again each frame */        \
    SCOPE void kh_clear_##name(kh_##name##_t *h)                                                \
    {                                                                                           \
        if (h && h->flags && h->slots) {                                                        \
            for (khint_t j = 0; j != h->n_buckets; ++j) {                                       \
                if (!__ac_iseither(h->flags, j) && h->keys[j] < h->nslots)                      \
                    h->slots[h->keys[j]] = KH_UID_NONE;                                         \
            }                                                                                   \
        }                                                                                       \
        kh_clear_##name##_base(h);                                                              \
    }                                                                                           \
                                                                                                \
    SCOPE khint_t kh_get_##name(const kh_##name##_t *h, khint32_t key)                          \
    {                                                                                           \
        if (key < h->nslots) {                                                                  \
            khint32_t x = h->slots[key];                                                        \
            return (x == KH_UID_NONE) ? h->n_buckets : x;                                       \
        }                                                                                       \
        /* Every uid put under the most kept has had its bucket kept */                         \
        if (h->slots_off || key >= KH_UID_MAX_SLOTS)                                            \
            return kh_get_##name##_base(h, key);                                                \
        return h->n_buckets;                                                                    \
    }                                                                                           \
                                                                                                \
    SCOPE int kh_resize_##name(kh_##name##_t *h, khint_t new_n_buckets)                         \
    {                                                                                           \
        int ret = kh_resize_##name##_base(h, new_n_buckets);                                    \
        if (ret == 0)                                                                           \
            kh_slots_rebuild_##name(h);                                                         \
        return ret;                                                                             \
    }                                                                                           \
                                                                                                \
    SCOPE khint_t kh_put_##name(kh_##name##_t *h, khint32_t key, int *ret)                      \
    {                                                                                           \
        /* The put rehashes the table first when it is this full */                             \
        int rehash = (h->n_occupied >= h->upper_bound);                                         \
        khint_t x = kh_put_##name##_base(h, key, ret);                                          \
        if (*ret == -1)                                                                         \
            return x;                                                                           \
        if (rehash)                                                                             \
            kh_slots_rebuild_##name(h);                                                         \
        kh_slot_note_##name(h, key, x);                                                         \
        return x;                                                                               \
    }                                                                                           \
                                                                                                \
    SCOPE void kh_del_##name(kh_##name##_t *h, khint_t x)                                       \
    {                                                                                           \
        if (x != h->n_buckets && !__ac_iseither(h->flags, x) && h->keys[x] < h->nslots)         \
            h->slots[h->keys[x]] = KH_UID_NONE;                                                 \
        kh_del_##name##_base(h, x);                                                             \
    }                                                                                           \
                                                                                                \
    SCOPE kh_##name##_t *kh_copy_##name(kh_##name##_t *h)                                       \
    {                                                                                           \
        kh_##name##_t *ret = kh_copy_##name##_base(h);                                          \
        if (ret) {                                                                              \
            ret->slots = NULL;                                                                  \
            ret->nslots = 0;                                                                    \
            ret->slots_off = 1;                                                                 \
        }                                                                                       \
        return ret;                                                                             \
    }                                                                                           \
                                                                                                \
    SCOPE kh_##name##_t *kh_copy_into_##name(kh_##name##_t *h, kh_##name##_t *dst)              \
    {                                                                                           \
        if (!dst)                                                                               \
            return kh_copy_##name(h);                                                           \
        khint32_t *slots = dst->slots;                                                          \
        dst->slots = NULL;                                                                      \
        dst->nslots = 0;                                                                        \
        dst->slots_off = 1;                                                                     \
        PF_FREE(slots);                                                                         \
        return kh_copy_into_##name##_base(h, dst);                                              \
    }

#define KHASH_MAP_INIT_UID(name, khval_t)                                                       \
    __KHASH_UID_TYPE(name, khval_t)                                                             \
    __KHASH_UID_IMPL(name, static kh_inline klib_unused, khval_t)

/* Which buckets of a table were written since a copy was taken of it, so that
 * the copy is brought up to date a chunk of buckets at a time. The table's
 * owner tells of every write: kh_dirty_note of a bucket written in place, put
 * or deleted, kh_dirty_moved of a table whose buckets may all have moved (a
 * resize, a clear, a table made anew).
 */
#define KH_DIRTY_CHUNK_LOG2 (6)
#define KH_DIRTY_CHUNK      (1u << KH_DIRTY_CHUNK_LOG2)

struct kh_dirty{
    uint64_t  ver;
    uint64_t  layout;
    /* By chunk of buckets: the version of its last write */
    uint64_t *chunk_ver;
    khint_t   nchunks;
};

/* What a copy holds of its source */
struct kh_dirty_mark{
    const void *src;
    uint64_t    ver;
    uint64_t    layout;
};

/* Whether a put to the table rehashes it first */
#define kh_dirty_rehashes(h) ((h)->n_occupied >= (h)->upper_bound)

static kh_inline klib_unused void kh_dirty_moved(struct kh_dirty *d)
{
    d->layout++;
}

static kh_inline klib_unused void kh_dirty_free(struct kh_dirty *d)
{
    PF_FREE(d->chunk_ver);
    d->chunk_ver = NULL;
    d->nchunks = 0;
    d->layout++;
}

static kh_inline klib_unused void kh_dirty_note(struct kh_dirty *d, khint_t n_buckets, khint_t x)
{
    khint_t nchunks = n_buckets >> KH_DIRTY_CHUNK_LOG2;
    if (nchunks != d->nchunks) {
        d->layout++;
        /* A table made anew is too small for chunks: asking for none of them would free the old ones a first time */
        if (nchunks == 0) {
            kh_dirty_free(d);
            return;
        }
        uint64_t *chunk_ver = (uint64_t*)PF_REALLOC(d->chunk_ver, nchunks * sizeof(uint64_t));
        if (!chunk_ver) {
            kh_dirty_free(d);
            return;
        }
        memset(chunk_ver, 0, nchunks * sizeof(uint64_t));
        d->chunk_ver = chunk_ver;
        d->nchunks = nchunks;
    }
    /* A table too small to keep chunks of is copied whole */
    if (d->nchunks > 0 && x < n_buckets)
        d->chunk_ver[x >> KH_DIRTY_CHUNK_LOG2] = ++d->ver;
}

/* After a put that returned the bucket x, given whether it rehashed the table */
static kh_inline klib_unused void kh_dirty_put(struct kh_dirty *d, khint_t n_buckets, khint_t x,
                                               int rehashed)
{
    if (rehashed)
        kh_dirty_moved(d);
    kh_dirty_note(d, n_buckets, x);
}

/* kh_copy_dirty_<name> copies the table into dst, which holds what its mark
 * says of it, copying only the chunks written since where it can */
#define KHASH_COPY_DIRTY(name, SCOPE, khkey_t, khval_t)                                         \
    SCOPE kh_##name##_t *kh_copy_dirty_##name(kh_##name##_t *h, const struct kh_dirty *d,       \
                                              kh_##name##_t *dst, struct kh_dirty_mark *mark)   \
    {                                                                                           \
        int whole = !dst || mark->src != h || mark->layout != d->layout                         \
                 || dst->n_buckets != h->n_buckets || d->nchunks == 0                           \
                 || (h->n_buckets >> KH_DIRTY_CHUNK_LOG2) != d->nchunks                         \
                 || !h->vals != !dst->vals;                                                     \
        if (whole) {                                                                            \
            dst = kh_copy_into_##name(h, dst);                                                  \
        } else {                                                                                \
            khint_t c = 0;                                                                      \
            while (c < d->nchunks) {                                                            \
                if (d->chunk_ver[c] <= mark->ver) {                                             \
                    c++;                                                                        \
                    continue;                                                                   \
                }                                                                               \
                khint_t end = c + 1;                                                            \
                while (end < d->nchunks && d->chunk_ver[end] > mark->ver)                       \
                    end++;                                                                      \
                khint_t b = c << KH_DIRTY_CHUNK_LOG2;                                           \
                khint_t nb = (end - c) << KH_DIRTY_CHUNK_LOG2;                                  \
                kmemcpy(&dst->flags[b >> 4], &h->flags[b >> 4], (nb >> 4) * sizeof(khint32_t)); \
                kmemcpy(&dst->keys[b], &h->keys[b], nb * sizeof(khkey_t));                      \
                if (h->vals)                                                                    \
                    kmemcpy(&dst->vals[b], &h->vals[b], nb * sizeof(khval_t));                  \
                c = end;                                                                        \
            }                                                                                   \
            dst->size = h->size;                                                                \
            dst->n_occupied = h->n_occupied;                                                    \
            dst->upper_bound = h->upper_bound;                                                  \
        }                                                                                       \
        *mark = dst ? (struct kh_dirty_mark){h, d->ver, d->layout} : (struct kh_dirty_mark){0}; \
        return dst;                                                                             \
    }

/*! @function
  @abstract     Instantiate a hash map containing 64-bit integer keys
  @param  name  Name of the hash table [symbol]
 */
#define KHASH_SET_INIT_INT64(name)                                      \
    KHASH_INIT(name, khint64_t, char, 0, kh_int64_hash_func, kh_int64_hash_equal)

/*! @function
  @abstract     Instantiate a hash map containing 64-bit integer keys
  @param  name  Name of the hash table [symbol]
  @param  khval_t  Type of values [type]
 */
#define KHASH_MAP_INIT_INT64(name, khval_t)                             \
    KHASH_INIT(name, khint64_t, khval_t, 1, kh_int64_hash_func, kh_int64_hash_equal)

typedef const char *kh_cstr_t;
/*! @function
  @abstract     Instantiate a hash map containing const char* keys
  @param  name  Name of the hash table [symbol]
 */
#define KHASH_SET_INIT_STR(name)                                        \
    KHASH_INIT(name, kh_cstr_t, char, 0, kh_str_hash_func, kh_str_hash_equal)

/*! @function
  @abstract     Instantiate a hash map containing const char* keys
  @param  name  Name of the hash table [symbol]
  @param  khval_t  Type of values [type]
 */
#define KHASH_MAP_INIT_STR(name, khval_t)                               \
    KHASH_INIT(name, kh_cstr_t, khval_t, 1, kh_str_hash_func, kh_str_hash_equal)

#endif /* __AC_KHASH_H */
