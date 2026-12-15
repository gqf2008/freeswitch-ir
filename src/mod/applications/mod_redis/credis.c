/* credis.c -- a C client library for Redis
 *
 * Copyright (c) 2009-2010, Jonas Romfelt <jonas at romfelt dot se>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   * Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *   * Neither the name of Redis nor the names of its contributors may be used
 *     to endorse or promote products derived from this software without
 *     specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#ifdef  _MSC_VER
#include <io.h>
#include <WinSock2.h>
typedef SOCKET credis_socket_t;
#define CREDIS_SOCK_INVALID INVALID_SOCKET
#else
#include <unistd.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/tcp.h>
#if defined(__FreeBSD__)
#include <netinet/in.h>
#endif
#include <arpa/inet.h>
typedef int credis_socket_t;
#define CREDIS_SOCK_INVALID -1
#endif
#include <fcntl.h>
#include <errno.h>
#include <assert.h>

#if defined(__linux__)
#include <strings.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#if defined(__has_include)
#if __has_include(<linux/io_uring.h>)
#include <linux/io_uring.h>
#define CR_URING_USE_UAPI 1
#endif
#endif

/* Older/minimal libc syscall lists may not know the io_uring syscall
 * numbers; fill them in only for architectures where the UAPI numbers are
 * stable and leave other architectures to compile io_uring out safely. */
#if !defined(__NR_io_uring_setup) || !defined(__NR_io_uring_enter)
# if defined(__x86_64__) || defined(__i386__) || defined(__aarch64__) || \
     defined(__powerpc__) || defined(__powerpc64__) || defined(__s390x__) || \
     defined(__riscv) || defined(__loongarch__)
#  ifndef __NR_io_uring_setup
#   define __NR_io_uring_setup 425
#  endif
#  ifndef __NR_io_uring_enter
#   define __NR_io_uring_enter 426
#  endif
# endif
#endif
#if defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
#define CR_URING_AVAILABLE 1
#endif
#endif

#include "credis.h"

#define CR_ERROR '-'
#define CR_INLINE '+'
#define CR_BULK '$'
#define CR_MULTIBULK '*'
#define CR_INT ':'

#define CR_BUFFER_SIZE 4096
#define CR_BUFFER_WATERMARK ((CR_BUFFER_SIZE)/10+1)
#define CR_MULTIBULK_SIZE 256

#define _STRINGIF(arg) #arg
#define STRINGIFY(arg) _STRINGIF(arg)

#define CR_VERSION_STRING_SIZE_STR STRINGIFY(CREDIS_VERSION_STRING_SIZE)

#ifdef PRINTDEBUG
#if !defined(_MSC_VER) && !defined(__FUNCTION__)
#define __FUNCTION__ (const char *)__func__
#endif
/* add -DPRINTDEBUG to CPPFLAGS in Makefile for debug outputs */
#define DEBUG(...)                                 \
  do {                                             \
    printf("%s() @ %d: ", __FUNCTION__, __LINE__); \
    printf(__VA_ARGS__);                           \
    printf("\n");                                  \
  } while (0)
#else
#define DEBUG(...)
#endif

/* Optional Linux io_uring backend for the credis socket send/recv path.
 *
 * Disabled by default.  Set FS_REDIS_IO_URING=1 (or true/yes/on) in the
 * process environment before mod_redis connects to opt in.  Toggle parsing is
 * strict: only 1/true/yes/on and 0/false/no/off (case-insensitive) are
 * accepted; any other value (including empty) is treated as disabled.  This
 * env-only switch is the sole precedence source (mod_redis.conf has no
 * io-uring XML toggle).  When the switch is absent, when the
 * kernel/syscall/io_uring_setup is unavailable or refuses the operation
 * (ENOSYS, EPERM/EACCES, seccomp, old kernel, mmap failure, ...), or on any
 * non-Linux build, credis keeps using the original select()+send()/recv()
 * path unchanged.
 *
 * Scope: only the self-managed Redis client socket in this file.  The
 * dependency-free credis library does not use libcurl/libdeps internals.
 * credis_connect() intentionally keeps its original blocking connect(2); the
 * io_uring ring is created only after the TCP connection is established.
 *
 * Ownership/lifecycle: credis is synchronous (one command in flight per
 * handle).  A send/recv SQE and its timeout SQE are submitted as a batch, and
 * the helper does not return until every submitted request has produced its
 * CQE (including cancelled requests).  Cancellation is issued with
 * IORING_OP_ASYNC_CANCEL and we keep draining until the target CQE arrives,
 * so caller buffers and the ring-owned timeout storage can never be reused
 * while the kernel still references them.  Every user_data carries the ring
 * generation, request sequence and operation id; CQEs that do not match the
 * current generation/sequence are discarded, never applied to live state.
 * A startup probe verifies the required opcodes before enabling the ring.
 *
 * If an error path cannot be drained back to pending == 0 (for example an
 * unsupported cancel completed while work was still in flight), the ring is
 * marked leaked and its fd, mappings and request buffers are permanently
 * retained: they are never closed, unmapped or reused.  credis_close() also
 * leaves the whole handle (socket, ring and buffers) allocated in that case
 * instead of freeing memory a pending kernel request might still touch.
 *
 * EAGAIN/EINTR and partial send results are handled by retrying with the
 * remaining deadline; a timeout returns the bytes already sent (matching the
 * old select() loop) or -2 for recv timeout.  No CQE is left pending when a
 * public credis call returns.
 */
#if defined(__linux__)

static int cr_receivedata(int fd, unsigned int msecs, char *buf, int size);
static int cr_senddata(int fd, unsigned int msecs, char *buf, int size);

#if defined(CR_URING_AVAILABLE)

#ifdef CR_URING_USE_UAPI
typedef struct io_uring_sqe cr_uring_sqe_t;
typedef struct io_uring_cqe cr_uring_cqe_t;
typedef struct io_uring_params cr_uring_params_t;

#ifndef IORING_ENTER_GETEVENTS
#define IORING_ENTER_GETEVENTS (1U << 0)
#endif
#ifndef IORING_FEAT_SINGLE_MMAP
#define IORING_FEAT_SINGLE_MMAP (1U << 0)
#endif
#ifndef IORING_OFF_SQ_RING
#define IORING_OFF_SQ_RING 0ULL
#endif
#ifndef IORING_OFF_CQ_RING
#define IORING_OFF_CQ_RING 0x8000000ULL
#endif
#ifndef IORING_OFF_SQES
#define IORING_OFF_SQES 0x10000000ULL
#endif

#define CR_URING_OFF_SQ_RING IORING_OFF_SQ_RING
#define CR_URING_OFF_CQ_RING IORING_OFF_CQ_RING
#define CR_URING_OFF_SQES IORING_OFF_SQES
#define CR_URING_ENTER_GETEVENTS IORING_ENTER_GETEVENTS
#define CR_URING_FEAT_SINGLE_MMAP IORING_FEAT_SINGLE_MMAP
#else
struct cr_io_uring_sqe {
  uint8_t opcode;
  uint8_t flags;
  uint16_t ioprio;
  int32_t fd;
  uint64_t off;
  uint64_t addr;
  uint32_t len;
  uint32_t op_flags;
  uint64_t user_data;
  uint16_t buf_index;
  uint16_t personality;
  int32_t splice_fd_in;
  uint64_t addr3;
  uint64_t pad2;
};

struct cr_io_uring_cqe {
  uint64_t user_data;
  int32_t res;
  uint32_t flags;
};

struct cr_io_uring_params {
  uint32_t sq_entries;
  uint32_t cq_entries;
  uint32_t flags;
  uint32_t sq_thread_cpu;
  uint32_t sq_thread_idle;
  uint32_t features;
  uint32_t wq_fd;
  uint32_t resv[3];
  struct {
    uint32_t head;
    uint32_t tail;
    uint32_t ring_mask;
    uint32_t ring_entries;
    uint32_t flags;
    uint32_t dropped;
    uint32_t array;
    uint32_t resv1;
    uint64_t resv2;
  } sq_off;
  struct {
    uint32_t head;
    uint32_t tail;
    uint32_t ring_mask;
    uint32_t ring_entries;
    uint32_t overflow;
    uint32_t cqes;
    uint32_t flags;
    uint32_t resv1;
    uint64_t resv2;
  } cq_off;
};

typedef struct cr_io_uring_sqe cr_uring_sqe_t;
typedef struct cr_io_uring_cqe cr_uring_cqe_t;
typedef struct cr_io_uring_params cr_uring_params_t;

#define CR_URING_OFF_SQ_RING 0ULL
#define CR_URING_OFF_CQ_RING 0x8000000ULL
#define CR_URING_OFF_SQES 0x10000000ULL
#define CR_URING_ENTER_GETEVENTS 1U
#define CR_URING_FEAT_SINGLE_MMAP 1U
#endif

/* ABI-stable opcode numbers from the Linux io_uring UAPI
 * (<linux/io_uring.h>).  Kept numeric so builds against older UAPI
 * headers that predate SEND/RECV/ACCEPT still compile; the runtime
 * startup probe verifies kernel support before enabling the ring. */
#define CR_URING_OP_TIMEOUT 11
#define CR_URING_OP_ASYNC_CANCEL 14
#define CR_URING_OP_SEND 26
#define CR_URING_OP_RECV 27

#define CR_URING_OPID_RECV 1
#define CR_URING_OPID_SEND 2
#define CR_URING_OPID_TIMEOUT 3
#define CR_URING_OPID_CANCEL 4

#define CR_URING_MAX_TARGETS 16

/* C99-compatible compile-time assertion (the build uses -std=c99 -pedantic). */
#define CR_URING_STATIC_ASSERT(cond, name) \
  typedef char cr_uring_static_assert_##name[(cond) ? 1 : -1]

struct cr_uring_timespec {
  int64_t tv_sec;
  int64_t tv_nsec;
};

CR_URING_STATIC_ASSERT(sizeof(cr_uring_sqe_t) == 64, unexpected_io_uring_sqe_size);
CR_URING_STATIC_ASSERT(sizeof(cr_uring_cqe_t) == 16, unexpected_io_uring_cqe_size);
CR_URING_STATIC_ASSERT(sizeof(cr_uring_params_t) == 120, unexpected_io_uring_params_size);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, opcode) == 0, sqe_opcode_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, fd) == 4, sqe_fd_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, off) == 8, sqe_off_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, addr) == 16, sqe_addr_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, len) == 24, sqe_len_offset);
#ifdef CR_URING_USE_UAPI
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, rw_flags) == 28, sqe_flags_field_offset);
#else
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, op_flags) == 28, sqe_op_flags_offset);
#endif
CR_URING_STATIC_ASSERT(offsetof(cr_uring_sqe_t, user_data) == 32, sqe_user_data_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_cqe_t, user_data) == 0, cqe_user_data_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_cqe_t, res) == 8, cqe_res_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_params_t, sq_off) == 40, params_sq_off_offset);
CR_URING_STATIC_ASSERT(offsetof(cr_uring_params_t, cq_off) == 80, params_cq_off_offset);
CR_URING_STATIC_ASSERT(sizeof(struct cr_uring_timespec) == 16, timespec_size);

typedef struct _cr_io_uring {
  int ring_fd;
  void *sq_ring_ptr;
  size_t sq_ring_size;
  void *cq_ring_ptr;
  size_t cq_ring_size;
  int single_mmap;
  unsigned *sq_head;
  unsigned *sq_tail;
  unsigned *sq_ring_mask;
  unsigned *sq_ring_entries;
  unsigned *sq_array;
  unsigned *cq_head;
  unsigned *cq_tail;
  unsigned *cq_ring_mask;
  unsigned *cq_ring_entries;
  cr_uring_sqe_t *sqes;
  size_t sqes_size;
  cr_uring_cqe_t *cqes;
  unsigned sq_work_tail;
  unsigned sq_work_count;
  unsigned pending;
  uint64_t targets[CR_URING_MAX_TARGETS];
  unsigned target_count;
  uint32_t generation;
  uint32_t seq;
  struct cr_uring_timespec timeout_ts;
  struct cr_uring_timespec probe_ts;
  char probe_dummy[1];
  int target_overflow;
  int active;
  int poisoned;
  int leaked;
} cr_io_uring;

/* Once any ring cannot confirm pending == 0, all future connections skip
 * io_uring and use the traditional select path.  That bounds intentional
 * ring/handle leaks to at most the rings already created, instead of leaking
 * a new ring on every subsequent connect/close cycle. */
static int cr_uring_globally_disabled = 0;

static int cr_uring_env_enabled(void)
{
  const char *v = getenv("FS_REDIS_IO_URING");

  if (!v || !*v)
    return 0;
  return !strcasecmp(v, "1") || !strcasecmp(v, "true") ||
         !strcasecmp(v, "yes") || !strcasecmp(v, "on");
}

static uint64_t cr_uring_user_data(uint32_t generation, uint32_t seq, int opid)
{
  return ((uint64_t)generation << 32) |
         ((uint64_t)(seq & 0xFFFFFFU) << 8) |
         (uint64_t)(opid & 0xFF);
}

static void cr_uring_target_remove(cr_io_uring *u, uint64_t ud)
{
  unsigned i;

  for (i = 0; i < u->target_count; i++) {
    if (u->targets[i] == ud) {
      u->targets[i] = u->targets[u->target_count - 1];
      u->target_count--;
      return;
    }
  }
}

static int cr_uring_submit(cr_io_uring *u, unsigned *submitted);

static void cr_uring_poison(cr_io_uring *u, int block_client_io)
{
  u->active = 0;
  u->leaked = 1;
  cr_uring_globally_disabled = 1;
  if (block_client_io)
    u->poisoned = 1;
}

static int cr_uring_cancel_result_fatal(int res)
{
  if (res >= 0)
    return 0;
  if (res == -ENOENT || res == -EALREADY || res == -EINPROGRESS)
    return 0;
  return 1;
}

static int cr_uring_drain(cr_io_uring *u, uint32_t seq);

static int cr_uring_destroy(cr_io_uring *u)
{
  size_t sqes_sz;

  if (!u)
    return 0;
  if (u->leaked) {
    cr_uring_globally_disabled = 1;
    DEBUG("leaking io_uring ring with %u pending requests", u->pending);
    return 1;
  }
  if (u->ring_fd < 0)
    return 0;

  if (u->sq_work_count) {
    __atomic_store_n(&u->sq_work_tail, __atomic_load_n(u->sq_tail, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    u->sq_work_count = 0;
  }
  if (u->pending || u->target_count || u->target_overflow) {
    if (cr_uring_drain(u, u->seq) != 0 || u->pending != 0) {
      cr_uring_poison(u, 1);
      DEBUG("destroy could not drain io_uring (%u pending), leaking ring", u->pending);
      return 1;
    }
  }

  sqes_sz = u->sqes_size;

  /* pending == 0: no kernel request can reference the ring or its buffers. */
  if (u->ring_fd >= 0) {
    close(u->ring_fd);
    u->ring_fd = -1;
  }
  if (u->sqes && sqes_sz)
    munmap(u->sqes, sqes_sz);
  if (u->single_mmap) {
    if (u->sq_ring_ptr)
      munmap(u->sq_ring_ptr, u->sq_ring_size);
  } else {
    if (u->sq_ring_ptr)
      munmap(u->sq_ring_ptr, u->sq_ring_size);
    if (u->cq_ring_ptr)
      munmap(u->cq_ring_ptr, u->cq_ring_size);
  }

  memset(u, 0, sizeof(*u));
  u->ring_fd = -1;
  return 0;
}

static int cr_uring_init(cr_io_uring *u)
{
  cr_uring_params_t p;
  size_t sq_sz, cq_sz, sqes_sz;
  long fd;
  int saved_errno;

  memset(u, 0, sizeof(*u));
  u->ring_fd = -1;
  if (cr_uring_globally_disabled) {
    errno = EOPNOTSUPP;
    return -1;
  }
  memset(&p, 0, sizeof(p));

  fd = syscall(__NR_io_uring_setup, 16, &p);
  if (fd < 0)
    return -1;
  u->ring_fd = (int)fd;

  sq_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
  cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(cr_uring_cqe_t);
  sqes_sz = p.sq_entries * sizeof(cr_uring_sqe_t);

  if (p.features & CR_URING_FEAT_SINGLE_MMAP) {
    size_t map_sz = sq_sz > cq_sz ? sq_sz : cq_sz;
    void *ptr = mmap(NULL, map_sz, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_POPULATE, u->ring_fd,
                     CR_URING_OFF_SQ_RING);
    if (ptr == MAP_FAILED)
      goto fail;
    u->sq_ring_ptr = u->cq_ring_ptr = ptr;
    u->sq_ring_size = u->cq_ring_size = map_sz;
    u->single_mmap = 1;
  } else {
    u->sq_ring_ptr = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_POPULATE, u->ring_fd,
                          CR_URING_OFF_SQ_RING);
    if (u->sq_ring_ptr == MAP_FAILED) {
      u->sq_ring_ptr = NULL;
      goto fail;
    }
    u->sq_ring_size = sq_sz;
    u->cq_ring_ptr = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_POPULATE, u->ring_fd,
                          CR_URING_OFF_CQ_RING);
    if (u->cq_ring_ptr == MAP_FAILED) {
      u->cq_ring_ptr = NULL;
      goto fail;
    }
    u->cq_ring_size = cq_sz;
  }

  u->sqes = mmap(NULL, sqes_sz, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_POPULATE, u->ring_fd, CR_URING_OFF_SQES);
  if (u->sqes == MAP_FAILED) {
    u->sqes = NULL;
    goto fail;
  }
  u->sqes_size = sqes_sz;

  u->sq_head = (unsigned *)((char *)u->sq_ring_ptr + p.sq_off.head);
  u->sq_tail = (unsigned *)((char *)u->sq_ring_ptr + p.sq_off.tail);
  u->sq_ring_mask = (unsigned *)((char *)u->sq_ring_ptr + p.sq_off.ring_mask);
  u->sq_ring_entries = (unsigned *)((char *)u->sq_ring_ptr + p.sq_off.ring_entries);
  u->sq_array = (unsigned *)((char *)u->sq_ring_ptr + p.sq_off.array);
  u->cq_head = (unsigned *)((char *)u->cq_ring_ptr + p.cq_off.head);
  u->cq_tail = (unsigned *)((char *)u->cq_ring_ptr + p.cq_off.tail);
  u->cq_ring_mask = (unsigned *)((char *)u->cq_ring_ptr + p.cq_off.ring_mask);
  u->cq_ring_entries = (unsigned *)((char *)u->cq_ring_ptr + p.cq_off.ring_entries);
  u->cqes = (cr_uring_cqe_t *)((char *)u->cq_ring_ptr + p.cq_off.cqes);

  u->generation = ((uint32_t)getpid() << 16) ^ (uint32_t)(uintptr_t)u;
  if (!u->generation)
    u->generation = 1;
  u->sq_work_tail = *u->sq_tail;
  u->sq_work_count = 0;
  u->pending = 0;
  u->seq = 0;
  u->active = 1;
  return 0;

fail:
  saved_errno = errno;
  if (u->sqes && sqes_sz)
    munmap(u->sqes, sqes_sz);
  if (u->single_mmap) {
    if (u->sq_ring_ptr)
      munmap(u->sq_ring_ptr, u->sq_ring_size);
  } else {
    if (u->sq_ring_ptr)
      munmap(u->sq_ring_ptr, u->sq_ring_size);
    if (u->cq_ring_ptr)
      munmap(u->cq_ring_ptr, u->cq_ring_size);
  }
  if (u->ring_fd >= 0)
    close(u->ring_fd);
  memset(u, 0, sizeof(*u));
  u->ring_fd = -1;
  errno = saved_errno;
  return -1;
}

static cr_uring_sqe_t *cr_uring_get_sqe(cr_io_uring *u)
{
  unsigned head, index;
  cr_uring_sqe_t *sqe;

  if (!u->active || u->leaked || u->poisoned)
    return NULL;

  head = __atomic_load_n(u->sq_head, __ATOMIC_ACQUIRE);
  if (u->sq_work_tail - head >= *u->sq_ring_entries)
    return NULL;

  index = u->sq_work_tail & *u->sq_ring_mask;
  sqe = &u->sqes[index];
  memset(sqe, 0, sizeof(*sqe));
  u->sq_array[index] = index;
  u->sq_work_tail++;
  u->sq_work_count++;
  return sqe;
}

static void cr_uring_note_submitted(cr_io_uring *u, const cr_uring_sqe_t *sqe)
{
  if (sqe->opcode == CR_URING_OP_ASYNC_CANCEL)
    return;
  if (u->target_count < CR_URING_MAX_TARGETS)
    u->targets[u->target_count++] = sqe->user_data;
  else
    u->target_overflow = 1;
}

/* Publish and submit all currently prepared SQEs.  On failure *submitted
 * reports how many SQEs the kernel actually consumed, and any unconsumed
 * entries are rolled back so later operations cannot accidentally submit
 * them.  pending/targets are updated strictly for consumed SQEs. */
static int cr_uring_submit(cr_io_uring *u, unsigned *submitted)
{
  unsigned work = u->sq_work_count;
  unsigned tail_to, start, consumed, i;

  if (submitted)
    *submitted = 0;
  if (!work)
    return 0;

  tail_to = u->sq_work_tail;
  start = tail_to - work;
  __atomic_store_n(u->sq_tail, tail_to, __ATOMIC_RELEASE);

  for (;;) {
    unsigned head = __atomic_load_n(u->sq_head, __ATOMIC_ACQUIRE);
    unsigned remaining = tail_to - head;
    long rc;

    if (!remaining)
      break;

    rc = syscall(__NR_io_uring_enter, u->ring_fd, remaining, 0, 0, NULL, 0);
    if (rc < 0) {
      if (errno == EINTR)
        continue;
      goto fail;
    }
    if ((unsigned)rc >= remaining)
      break;
    if ((unsigned)rc == 0) {
      unsigned head2 = __atomic_load_n(u->sq_head, __ATOMIC_ACQUIRE);
      if (head2 == head)
        goto fail;
    }
  }

  for (i = 0; i < work; i++) {
    unsigned index = (start + i) & *u->sq_ring_mask;
    cr_uring_note_submitted(u, &u->sqes[index]);
  }
  u->pending += work;
  u->sq_work_count = 0;
  if (submitted)
    *submitted = work;
  return 0;

fail:
  {
    unsigned head_now = __atomic_load_n(u->sq_head, __ATOMIC_ACQUIRE);
    int diff = (int)(head_now - start);
    consumed = diff > 0 ? (unsigned)diff : 0;
    if (consumed > work)
      consumed = work;
  }
  for (i = 0; i < consumed; i++) {
    unsigned index = (start + i) & *u->sq_ring_mask;
    cr_uring_note_submitted(u, &u->sqes[index]);
  }
  u->pending += consumed;
  if (consumed < work) {
    unsigned new_tail = start + consumed;
    __atomic_store_n(u->sq_tail, new_tail, __ATOMIC_RELEASE);
    u->sq_work_tail = new_tail;
  }
  u->sq_work_count = 0;
  if (submitted)
    *submitted = consumed;
  return -1;
}

static int cr_uring_reap(cr_io_uring *u, cr_uring_cqe_t *out)
{
  unsigned head = __atomic_load_n(u->cq_head, __ATOMIC_ACQUIRE);
  unsigned tail = __atomic_load_n(u->cq_tail, __ATOMIC_ACQUIRE);

  if (head == tail)
    return 0;
  *out = u->cqes[head & *u->cq_ring_mask];
  __atomic_store_n(u->cq_head, head + 1, __ATOMIC_RELEASE);
  return 1;
}

static int cr_uring_reap_one(cr_io_uring *u, uint32_t seq,
                             cr_uring_cqe_t *out, int *opid_out)
{
  for (;;) {
    uint32_t gen, cseq;
    int opid;
    int got = cr_uring_reap(u, out);

    if (got <= 0)
      return got;
    gen = (uint32_t)(out->user_data >> 32);
    cseq = (uint32_t)((out->user_data >> 8) & 0xFFFFFFU);
    if (gen != u->generation || cseq != seq)
      continue; /* stale/foreign completion: discard */
    opid = (int)(out->user_data & 0xFFU);
    if (opid != CR_URING_OPID_CANCEL)
      cr_uring_target_remove(u, out->user_data);
    if (u->pending > 0)
      u->pending--;
    if (opid_out)
      *opid_out = opid;
    return 1;
  }
}

static int cr_uring_wait(cr_io_uring *u)
{
  for (;;) {
    long rc = syscall(__NR_io_uring_enter, u->ring_fd, 0, 1,
                      CR_URING_ENTER_GETEVENTS, NULL, 0);
    if (rc < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    return 0;
  }
}

static int cr_uring_prep_cancels(cr_io_uring *u, uint32_t seq)
{
  unsigned saved_tail = u->sq_work_tail;
  unsigned saved_count = u->sq_work_count;
  unsigned i;
  uint64_t cancel_ud = cr_uring_user_data(u->generation, seq, CR_URING_OPID_CANCEL);

  for (i = 0; i < u->target_count; i++) {
    cr_uring_sqe_t *sqe = cr_uring_get_sqe(u);

    if (!sqe) {
      u->sq_work_tail = saved_tail;
      u->sq_work_count = saved_count;
      return -1;
    }
    sqe->opcode = CR_URING_OP_ASYNC_CANCEL;
    sqe->fd = -1;
    sqe->addr = u->targets[i];
    sqe->user_data = cancel_ud;
  }
  return 0;
}

/* Cancel every tracked target and reap until pending == 0.  Callers that get
 * -1 must poison/leak the ring instead of closing or freeing it. */
static int cr_uring_drain(cr_io_uring *u, uint32_t seq)
{
  int cancel_sent = 0;

  if (!u)
    return -1;
  if (u->target_overflow)
    return -1;

  while (u->pending > 0) {
    for (;;) {
      cr_uring_cqe_t cqe;
      int opid;
      int got = cr_uring_reap_one(u, seq, &cqe, &opid);

      if (got < 0)
        return -1;
      if (!got)
        break;
      if (opid == CR_URING_OPID_CANCEL && cr_uring_cancel_result_fatal(cqe.res))
        return -1;
      if (!u->pending)
        break;
    }

    if (!u->pending)
      break;

    if (!cancel_sent && u->target_count > 0) {
      unsigned submitted = 0;

      cancel_sent = 1;
      if (cr_uring_prep_cancels(u, seq) < 0)
        return -1;
      if (cr_uring_submit(u, &submitted) < 0)
        return -1;
      continue;
    }

    if (cr_uring_wait(u) < 0)
      return -1;
  }

  if (u->pending)
    return -1;
  u->target_count = 0;
  u->target_overflow = 0;
  return 0;
}

/* Best-effort cleanup used on every error path.  Returns 0 when pending has
 * been driven to zero; otherwise the ring is marked leaked (and optionally
 * blocks further client I/O). */
static int cr_uring_abort(cr_io_uring *u, uint32_t seq, int block_client_io)
{
  if (!u)
    return -1;
  if (u->sq_work_count) {
    __atomic_store_n(&u->sq_work_tail, __atomic_load_n(u->sq_tail, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    u->sq_work_count = 0;
  }
  if (u->pending == 0) {
    u->target_count = 0;
    u->target_overflow = 0;
    return 0;
  }
  if (cr_uring_drain(u, seq) == 0)
    return 0;
  cr_uring_poison(u, block_client_io);
  return -1;
}

static int cr_uring_probe_result_unsupported(int res)
{
  return res == -EINVAL || res == -EOPNOTSUPP || res == -ENOSYS ||
         res == -EPERM || res == -EACCES;
}

/* Probe the opcodes credis uses before enabling the ring.  On older kernels
 * io_uring may exist while RECV/SEND/TIMEOUT/ASYNC_CANCEL are unsupported
 * (CQE res -EINVAL/-EOPNOTSUPP/-ENOSYS).  Invalid fds return -EBADF and a
 * missing cancel target returns -ENOENT on a supporting kernel, so all probe
 * requests complete immediately without blocking or touching real sockets.
 * Probe request buffers live in the ring object, not on the stack. */
static int cr_uring_probe(cr_io_uring *u)
{
  cr_uring_sqe_t *sqe;
  uint64_t cancel_target;
  uint64_t ud_send, ud_recv, ud_timeout, ud_cancel;
  uint32_t seq;
  unsigned seen = 0;
  unsigned submitted = 0;
  int unsupported = 0;

  if (!u || !u->active || u->poisoned)
    return -1;
  if (u->sq_work_count) {
    __atomic_store_n(&u->sq_work_tail, __atomic_load_n(u->sq_tail, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    u->sq_work_count = 0;
  }
  if (u->pending || u->target_count || u->target_overflow) {
    if (cr_uring_abort(u, u->seq, 0) != 0)
      return -1;
  }

  u->seq = (u->seq + 1) & 0xFFFFFFU;
  if (!u->seq)
    u->seq = 1;
  seq = u->seq;
  ud_send = cr_uring_user_data(u->generation, seq, CR_URING_OPID_SEND);
  ud_recv = cr_uring_user_data(u->generation, seq, CR_URING_OPID_RECV);
  ud_timeout = cr_uring_user_data(u->generation, seq, CR_URING_OPID_TIMEOUT);
  ud_cancel = cr_uring_user_data(u->generation, seq, CR_URING_OPID_CANCEL);
  cancel_target = cr_uring_user_data(u->generation, seq, 0xEE);

  u->probe_dummy[0] = 0;
  memset(&u->probe_ts, 0, sizeof(u->probe_ts));

  sqe = cr_uring_get_sqe(u);
  if (!sqe)
    goto prep_fail;
  sqe->opcode = CR_URING_OP_SEND;
  sqe->fd = -1;
  sqe->addr = (uint64_t)(uintptr_t)u->probe_dummy;
  sqe->len = 1;
  sqe->user_data = ud_send;

  sqe = cr_uring_get_sqe(u);
  if (!sqe)
    goto prep_fail;
  sqe->opcode = CR_URING_OP_RECV;
  sqe->fd = -1;
  sqe->addr = (uint64_t)(uintptr_t)u->probe_dummy;
  sqe->len = 1;
  sqe->user_data = ud_recv;

  sqe = cr_uring_get_sqe(u);
  if (!sqe)
    goto prep_fail;
  sqe->opcode = CR_URING_OP_TIMEOUT;
  sqe->fd = -1;
  sqe->addr = (uint64_t)(uintptr_t)&u->probe_ts;
  sqe->len = 1;
  sqe->user_data = ud_timeout;

  sqe = cr_uring_get_sqe(u);
  if (!sqe)
    goto prep_fail;
  sqe->opcode = CR_URING_OP_ASYNC_CANCEL;
  sqe->fd = -1;
  sqe->addr = cancel_target;
  sqe->user_data = ud_cancel;

  if (cr_uring_submit(u, &submitted) < 0) {
    if (cr_uring_abort(u, seq, 0) != 0)
      return -1;
    return -1;
  }

  while (u->pending > 0) {
    for (;;) {
      cr_uring_cqe_t cqe;
      int opid, bit;
      int got = cr_uring_reap_one(u, seq, &cqe, &opid);

      if (got < 0) {
        if (cr_uring_abort(u, seq, 0) != 0)
          return -1;
        return -1;
      }
      if (!got)
        break;
      if (opid == CR_URING_OPID_RECV)
        bit = 1;
      else if (opid == CR_URING_OPID_SEND)
        bit = 2;
      else if (opid == CR_URING_OPID_TIMEOUT)
        bit = 4;
      else if (opid == CR_URING_OPID_CANCEL)
        bit = 8;
      else
        bit = 0;
      if (!bit) {
        unsupported = 1;
      } else {
        if (opid == CR_URING_OPID_CANCEL) {
          if (cqe.res < 0 && cqe.res != -ENOENT)
            unsupported = 1;
        } else if (cr_uring_probe_result_unsupported(cqe.res)) {
          /* EPERM/EACCES usually means seccomp or io_uring_disabled; treat
           * them as unsupported so connect falls back cleanly instead of
           * believing the probe passed. */
          unsupported = 1;
        }
        seen |= (unsigned)bit;
      }
      if (!u->pending)
        break;
    }

    if (!u->pending)
      break;
    if (cr_uring_wait(u) < 0) {
      if (cr_uring_abort(u, seq, 0) != 0)
        return -1;
      return -1;
    }
  }

  if (u->pending || u->target_count || u->target_overflow || submitted != 4) {
    if (cr_uring_abort(u, seq, 0) != 0)
      return -1;
    return -1;
  }
  u->target_count = 0;
  return (!unsupported && seen == 15) ? 0 : -1;

prep_fail:
  __atomic_store_n(&u->sq_work_tail, __atomic_load_n(u->sq_tail, __ATOMIC_ACQUIRE),
                   __ATOMIC_RELEASE);
  u->sq_work_count = 0;
  return -1;
}

/* Zero-deadline recv/send must not race a zero-duration io_uring TIMEOUT
 * against I/O that is already ready.  Delegate exactly to the traditional
 * zero-timeout select()+recv/send path for that boundary case. */
static int cr_uring_zero_io(int fd, int is_send, char *buf, int size, int *timed_out)
{
  if (is_send) {
    int rc = cr_senddata(fd, 0, buf, size);

    if (rc < 0)
      return -errno;
    if (rc < size && timed_out)
      *timed_out = 1;
    return rc;
  } else {
    int rc = cr_receivedata(fd, 0, buf, size);

    if (rc == -2) {
      if (timed_out)
        *timed_out = 1;
      return -ETIMEDOUT;
    }
    if (rc < 0)
      return -errno;
    return rc;
  }
}

/* Perform one send()/recv() attempt with a timeout using io_uring.
 * Returns >=0 bytes, or -errno.  On timeout returns -ETIMEDOUT and sets
 * *timed_out.  The caller buffer and ring-owned timeout stay valid until
 * every submitted request has completed (including cancelled requests). */
static int cr_uring_one_io(cr_io_uring *u, int fd, int is_send, char *buf,
                           int size, unsigned int msecs, int *timed_out)
{
  cr_uring_sqe_t *sqe;
  uint64_t io_ud, to_ud;
  uint32_t seq;
  unsigned saved_tail, saved_count;
  unsigned submitted = 0;
  int io_done = 0, timeout_done = 0, cancel_sent = 0;
  int cancel_fatal = 0, unknown = 0;
  int io_res = 0, timeout_res = 0, io_opid;

  if (timed_out)
    *timed_out = 0;
  if (!u || !u->active || u->poisoned)
    return -EINVAL;

  if (u->sq_work_count) {
    __atomic_store_n(&u->sq_work_tail, __atomic_load_n(u->sq_tail, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);
    u->sq_work_count = 0;
  }
  if (u->pending || u->target_count || u->target_overflow) {
    if (cr_uring_abort(u, u->seq, 1) != 0)
      return -EIO;
  }

  if (msecs == 0)
    return cr_uring_zero_io(fd, is_send, buf, size, timed_out);

  u->seq = (u->seq + 1) & 0xFFFFFFU;
  if (!u->seq)
    u->seq = 1;
  seq = u->seq;
  io_opid = is_send ? CR_URING_OPID_SEND : CR_URING_OPID_RECV;
  io_ud = cr_uring_user_data(u->generation, seq, io_opid);
  to_ud = cr_uring_user_data(u->generation, seq, CR_URING_OPID_TIMEOUT);

  saved_tail = u->sq_work_tail;
  saved_count = u->sq_work_count;

  sqe = cr_uring_get_sqe(u);
  if (!sqe)
    return -EIO;
  sqe->opcode = is_send ? CR_URING_OP_SEND : CR_URING_OP_RECV;
  sqe->fd = fd;
  sqe->addr = (uint64_t)(uintptr_t)buf;
  sqe->len = (uint32_t)size;
  sqe->user_data = io_ud;

  u->timeout_ts.tv_sec = (int64_t)(msecs / 1000);
  u->timeout_ts.tv_nsec = (int64_t)((msecs % 1000) * 1000000U);

  sqe = cr_uring_get_sqe(u);
  if (!sqe) {
    u->sq_work_tail = saved_tail;
    u->sq_work_count = saved_count;
    return -EIO;
  }
  sqe->opcode = CR_URING_OP_TIMEOUT;
  sqe->fd = -1;
  sqe->addr = (uint64_t)(uintptr_t)&u->timeout_ts;
  sqe->len = 1;
  sqe->user_data = to_ud;

  if (cr_uring_submit(u, &submitted) < 0 || submitted != 2) {
    DEBUG("io_uring submit failed: %s", strerror(errno));
    if (cr_uring_abort(u, seq, 1) != 0)
      return -EIO;
    return -EIO;
  }

  for (;;) {
    int got_any = 0;

    for (;;) {
      cr_uring_cqe_t cqe;
      int opid;
      int got = cr_uring_reap_one(u, seq, &cqe, &opid);

      if (got < 0) {
        if (cr_uring_abort(u, seq, 1) != 0)
          return -EIO;
        return -EIO;
      }
      if (!got)
        break;
      got_any = 1;

      if (opid == CR_URING_OPID_CANCEL) {
        if (cr_uring_cancel_result_fatal(cqe.res))
          cancel_fatal = 1;
      } else if (opid == io_opid) {
        if (!io_done) {
          io_done = 1;
          io_res = cqe.res;
        }
      } else if (opid == CR_URING_OPID_TIMEOUT) {
        if (!timeout_done) {
          timeout_done = 1;
          timeout_res = cqe.res;
        }
      } else {
        unknown = 1;
      }

      if (!u->pending)
        break;
    }

    if (!u->pending)
      break;

    if (cancel_fatal) {
      /* Runtime cancel failure: we cannot guarantee pending == 0 without
       * risking an unbounded wait.  Permanently leak the ring and buffers. */
      cr_uring_poison(u, 1);
      return -EIO;
    }
    if (unknown) {
      if (cr_uring_abort(u, seq, 1) != 0)
        return -EIO;
      return -EIO;
    }

    if (got_any && !cancel_sent) {
      cancel_sent = 1;
      if (cr_uring_prep_cancels(u, seq) < 0) {
        if (cr_uring_abort(u, seq, 1) != 0)
          return -EIO;
        return -EIO;
      }
      if (cr_uring_submit(u, &submitted) < 0) {
        if (cr_uring_abort(u, seq, 1) != 0)
          return -EIO;
        return -EIO;
      }
      continue;
    }

    if (cr_uring_wait(u) < 0) {
      if (cr_uring_abort(u, seq, 1) != 0)
        return -EIO;
      return -EIO;
    }
  }

  if (u->pending != 0) {
    if (cr_uring_abort(u, seq, 1) != 0)
      return -EIO;
    return -EIO;
  }
  u->target_count = 0;
  u->target_overflow = 0;

  if (io_done && io_res >= 0)
    return io_res;
  if (timeout_done && timeout_res == -ETIME) {
    if (timed_out)
      *timed_out = 1;
    return -ETIMEDOUT;
  }
  if (timeout_done && io_done && io_res == -ECANCELED) {
    if (timed_out)
      *timed_out = 1;
    return -ETIMEDOUT;
  }
  if (io_done)
    return io_res;
  return -EIO;
}

static int cr_uring_recv(cr_io_uring *u, int fd, unsigned int msecs,
                         char *buf, int size)
{
  struct timespec start, now;
  unsigned int total_ms = msecs;
  int rc;

  if (size <= 0)
    return 0;
  clock_gettime(CLOCK_MONOTONIC, &start);

  for (;;) {
    unsigned int elapsed_ms, remaining_ms;
    int timed_out = 0;

    clock_gettime(CLOCK_MONOTONIC, &now);
    elapsed_ms = (unsigned int)((now.tv_sec - start.tv_sec) * 1000 +
                                (now.tv_nsec - start.tv_nsec) / 1000000L);
    remaining_ms = elapsed_ms >= total_ms ? 0 : total_ms - elapsed_ms;

    rc = cr_uring_one_io(u, fd, 0, buf, size, remaining_ms, &timed_out);
    if (timed_out)
      return -2;
    if (rc >= 0)
      return rc;
    if (rc != -EINTR && rc != -EAGAIN)
      return -1;
    if (elapsed_ms >= total_ms)
      return -2;
  }
}

static int cr_uring_send(cr_io_uring *u, int fd, unsigned int msecs,
                         char *buf, int size)
{
  struct timespec start, now;
  int sent = 0;
  unsigned int total_ms = msecs;

  if (size <= 0)
    return 0;
  clock_gettime(CLOCK_MONOTONIC, &start);

  while (sent < size) {
    unsigned int elapsed_ms, remaining_ms;
    int timed_out = 0;
    int rc;

    clock_gettime(CLOCK_MONOTONIC, &now);
    elapsed_ms = (unsigned int)((now.tv_sec - start.tv_sec) * 1000 +
                                (now.tv_nsec - start.tv_nsec) / 1000000L);
    remaining_ms = elapsed_ms >= total_ms ? 0 : total_ms - elapsed_ms;

    rc = cr_uring_one_io(u, fd, 1, buf + sent, size - sent, remaining_ms,
                         &timed_out);
    if (rc > 0) {
      sent += rc;
      continue;
    }
    if (timed_out || rc == -ETIMEDOUT)
      break;
    if (rc == -EINTR || rc == -EAGAIN) {
      if (elapsed_ms >= total_ms)
        break;
      continue;
    }
    if (rc == 0)
      return sent;
    return -1;
  }

  return sent;
}

#endif /* CR_URING_AVAILABLE */
#endif /* __linux__ */

typedef struct _cr_buffer {
  char *data;
  int idx;
  int len;
  int size;
} cr_buffer;

typedef struct _cr_multibulk {
  char **bulks;
  int *idxs;
  int size;
  int len;
} cr_multibulk;

typedef struct _cr_reply {
  int integer;
  char *line;
  char *bulk;
  cr_multibulk multibulk;
} cr_reply;

typedef struct _cr_redis {
  int fd;
  char *ip;
  int port;
  int timeout;
  cr_buffer buf;
  cr_reply reply;
  int error;
#if defined(CR_URING_AVAILABLE)
  cr_io_uring uring;
#endif
} cr_redis;


/* Returns pointer to the '\r' of the first occurence of "\r\n", or NULL
 * if not found */
static char * cr_findnl(char *buf, int len) {
  while (--len >= 0) {
    if (*(buf++) == '\r')
      if (*buf == '\n')
        return --buf;
  }
  return NULL;
}

/* Allocate at least `size' bytes more buffer memory, keeping content of
 * previously allocated memory untouched.
 * Returns:
 *   0  on success
 *  -1  on error, i.e. more memory not available */
static int cr_moremem(cr_buffer *buf, int size)
{
  char *ptr;
  int total, n;

  n = size / CR_BUFFER_SIZE + 1;
  total = buf->size + n * CR_BUFFER_SIZE;

  DEBUG("allocate %d x CR_BUFFER_SIZE, total %d bytes", n, total);

  ptr = realloc(buf->data, total);
  if (ptr == NULL)
    return -1;

  buf->data = ptr;
  buf->size = total;
  return 0;
}

/* Allocate at least `size' more multibulk storage, keeping content of
 * previously allocated memory untouched.
 * Returns:
 *   0  on success
 *  -1  on error, i.e. more memory not available */
static int cr_morebulk(cr_multibulk *mb, int size)
{
  char **cptr;
  int *iptr;
  int total, n;

  n = (size / CR_MULTIBULK_SIZE + 1) * CR_MULTIBULK_SIZE;
  total = mb->size + n;

  DEBUG("allocate %d x CR_MULTIBULK_SIZE, total %d (%lu bytes)",
        n, total, total * ((sizeof(char *)+sizeof(int))));
  cptr = realloc(mb->bulks, total * sizeof(char *));

  if (cptr == NULL)
    return CREDIS_ERR_NOMEM;

  iptr = realloc(mb->idxs, total * sizeof(int));

  if (iptr == NULL) {
    free(cptr);
    return CREDIS_ERR_NOMEM;
   }

  mb->bulks = cptr;
  mb->idxs = iptr;
  mb->size = total;
  return 0;
}

/* Appends a string `str' to the end of buffer `buf'. If available memory
 * in buffer is not enough to hold `str' more memory is allocated to the
 * buffer. If `space' is not 0 `str' is padded with a space.
 * Returns:
 *   0  on success
 *  <0  on error, i.e. more memory not available */
static int cr_appendstr(cr_buffer *buf, const char *str, int space)
{
  int rc, avail;
  char *format = (space==0?"%s":" %s");

  /* TODO instead of using formatted print use memcpy() and don't
     blindly add a space before `str' */

  avail = buf->size - buf->len;
  rc = snprintf(buf->data + buf->len, avail, format, str);
  if (rc >= avail) {
    DEBUG("truncated, get more memory and try again");
    if (cr_moremem(buf, rc - avail + 1))
      return CREDIS_ERR_NOMEM;

    avail = buf->size - buf->len;
    rc = snprintf(buf->data + buf->len, avail, format, str);
  }
  buf->len += rc;

  return 0;
}

/* Appends an array of strings `strv' to the end of buffer `buf', each
 * separated with a space. If `newline' is not 0 "\r\n" is added last
 * to buffer.
 * Returns:
 *   0  on success
 *  <0  on error, i.e. more memory not available */
int cr_appendstrarray(cr_buffer *buf, int strc, const char **strv, int newline)
{
  int rc, i;

  for (i = 0; i < strc; i++) {
    if ((rc = cr_appendstr(buf, strv[i], 1)) != 0)
      return rc;
  }

  if (newline) {
    if ((rc = cr_appendstr(buf, "\r\n", 0)) != 0)
      return rc;
  }

  return 0;
}

/* Receives at most `size' bytes from socket `fd' to `buf'. Times out after
 * `msecs' milliseconds if no data has yet arrived.
 * Returns:
 *  >0  number of read bytes on success
 *   0  server closed connection
 *  -1  on error
 *  -2  on timeout */
static int cr_receivedata(int fd, unsigned int msecs, char *buf, int size)
{
  fd_set fds;
  struct timeval tv;
  int rc;

  tv.tv_sec = msecs/1000;
  tv.tv_usec = (msecs%1000)*1000;

  FD_ZERO(&fds);
  FD_SET(fd, &fds);

  rc = select(fd+1, &fds, NULL, NULL, &tv);

  if (rc > 0)
    return recv(fd, buf, size, 0);
  else if (rc == 0)
    return -2;
  else
    return -1;
}

/* Sends `size' bytes from `buf' to socket `fd' and times out after `msecs'
 * milliseconds if not all data has been sent.
 * Returns:
 *  >0  number of bytes sent; if less than `size' it means that timeout occurred
 *  -1  on error */
static int cr_senddata(int fd, unsigned int msecs, char *buf, int size)
{
  fd_set fds;
  struct timeval tv;
  int rc, sent=0;

  /* NOTE: On Linux, select() modifies timeout to reflect the amount
   * of time not slept, on other systems it is likely not the same */
  tv.tv_sec = msecs/1000;
  tv.tv_usec = (msecs%1000)*1000;

  while (sent < size) {
    FD_ZERO(&fds);
    FD_SET(fd, &fds);

    rc = select(fd+1, NULL, &fds, NULL, &tv);

    if (rc > 0) {
      rc = send(fd, buf+sent, size-sent, 0);
      if (rc < 0)
        return -1;
      sent += rc;
    }
    else if (rc == 0) /* timeout */
      break;
    else
      return -1;
  }

  return sent;
}

/* Buffered read line, returns pointer to zero-terminated string
 * and length of that string. `start' specifies from which byte
 * to start looking for "\r\n".
 * Returns:
 *  >0  length of string to which pointer `line' refers. `idx' is
 *      an optional pointer for returning start index of line with
 *      respect to buffer.
 *   0  connection to Redis server was closed
 *  -1  on error, i.e. a string is not available */
static int cr_readln(REDIS rhnd, int start, char **line, int *idx)
{
  cr_buffer *buf = &(rhnd->buf);
  char *nl;
  int rc, len, avail, more;

#if defined(CR_URING_AVAILABLE)
  if (rhnd->uring.poisoned)
    return -1;
#endif

  /* do we need more data before we expect to find "\r\n"? */
  if ((more = buf->idx + start + 2 - buf->len) < 0)
    more = 0;

  while (more > 0 ||
         (nl = cr_findnl(buf->data + buf->idx + start, buf->len - (buf->idx + start))) == NULL) {
    avail = buf->size - buf->len;
    if (avail < CR_BUFFER_WATERMARK || avail < more) {
      DEBUG("available buffer memory is low, get more memory");
      if (cr_moremem(buf, more>0?more:1))
        return CREDIS_ERR_NOMEM;

      avail = buf->size - buf->len;
    }

#if defined(CR_URING_AVAILABLE)
    if (rhnd->uring.active)
      rc = cr_uring_recv(&rhnd->uring, rhnd->fd, rhnd->timeout,
                         buf->data + buf->len, avail);
    else
      rc = cr_receivedata(rhnd->fd, rhnd->timeout, buf->data + buf->len, avail);
#else
    rc = cr_receivedata(rhnd->fd, rhnd->timeout, buf->data + buf->len, avail);
#endif
    if (rc > 0) {
      DEBUG("received %d bytes: %s", rc, buf->data + buf->len);
      buf->len += rc;
    }
    else if (rc == 0)
      return 0; /* EOF reached, connection terminated */
    else
      return -1; /* error */

    /* do we need more data before we expect to find "\r\n"? */
    if ((more = buf->idx + start + 2 - buf->len) < 0)
      more = 0;
  }

  *nl = '\0'; /* zero terminate */

  *line = buf->data + buf->idx;
  if (idx)
    *idx = buf->idx;
  len = (int)(nl - *line);
  buf->idx = (int)((nl - buf->data) + 2); /* skip "\r\n" */

  DEBUG("size=%d, len=%d, idx=%d, start=%d, line=%s",
        buf->size, buf->len, buf->idx, start, *line);

  return len;
}

static int cr_receivemultibulk(REDIS rhnd, char *line)
{
  int bnum, blen, i, idx=0;

  bnum = atoi(line);

  if (bnum == -1) {
    rhnd->reply.multibulk.len = 0; /* no data or key didn't exist */
    return 0;
  }
  else if (bnum > rhnd->reply.multibulk.size) {
    DEBUG("available multibulk storage is low, get more memory");
    if (cr_morebulk(&(rhnd->reply.multibulk), bnum - rhnd->reply.multibulk.size))
      return CREDIS_ERR_NOMEM;
  }

  for (i = 0; bnum > 0 && cr_readln(rhnd, 0, &line, NULL) > 0; i++, bnum--) {
    if (*(line++) != CR_BULK)
      return CREDIS_ERR_PROTOCOL;

    blen = atoi(line);
    if (blen == -1)
      rhnd->reply.multibulk.idxs[i] = -1;
    else {
      if (cr_readln(rhnd, blen, &line, &idx) != blen)
        return CREDIS_ERR_PROTOCOL;

      rhnd->reply.multibulk.idxs[i] = idx;
    }
  }

  if (bnum != 0) {
    DEBUG("bnum != 0, bnum=%d, rc=%d", bnum, rc);
    return CREDIS_ERR_PROTOCOL;
  }

  rhnd->reply.multibulk.len = i;
  for (i = 0; i < rhnd->reply.multibulk.len; i++) {
    if (rhnd->reply.multibulk.idxs[i] > 0)
      rhnd->reply.multibulk.bulks[i] = rhnd->buf.data + rhnd->reply.multibulk.idxs[i];
    else
      rhnd->reply.multibulk.bulks[i] = NULL;
  }

  return 0;
}

static int cr_receivebulk(REDIS rhnd, char *line)
{
  int blen;

  blen = atoi(line);
  if (blen == -1) {
    rhnd->reply.bulk = NULL; /* key didn't exist */
    return 0;
  }
  if (cr_readln(rhnd, blen, &line, NULL) >= 0) {
    rhnd->reply.bulk = line;
    return 0;
  }

  return CREDIS_ERR_PROTOCOL;
}

static int cr_receiveinline(REDIS rhnd, char *line)
{
  rhnd->reply.line = line;
  return 0;
}

static int cr_receiveint(REDIS rhnd, char *line)
{
  rhnd->reply.integer = atoi(line);
  return 0;
}

static int cr_receiveerror(REDIS rhnd, char *line)
{
  rhnd->reply.line = line;
  return CREDIS_ERR_PROTOCOL;
}

static int cr_receivereply(REDIS rhnd, char recvtype)
{
  char *line, prefix=0;

  /* reset common send/receive buffer */
  rhnd->buf.len = 0;
  rhnd->buf.idx = 0;

  if (cr_readln(rhnd, 0, &line, NULL) > 0) {
    prefix = *(line++);

    if (prefix != recvtype && prefix != CR_ERROR)
      return CREDIS_ERR_PROTOCOL;

    switch(prefix) {
    case CR_ERROR:
      return cr_receiveerror(rhnd, line);
    case CR_INLINE:
      return cr_receiveinline(rhnd, line);
    case CR_INT:
      return cr_receiveint(rhnd, line);
    case CR_BULK:
      return cr_receivebulk(rhnd, line);
    case CR_MULTIBULK:
      return cr_receivemultibulk(rhnd, line);
    }
  }

  return CREDIS_ERR_RECV;
}

static void cr_delete(REDIS rhnd)
{
  if (!rhnd) return;
  if (rhnd->reply.multibulk.bulks != NULL)
    free(rhnd->reply.multibulk.bulks);
  if (rhnd->reply.multibulk.idxs != NULL)
    free(rhnd->reply.multibulk.idxs);
  if (rhnd->buf.data != NULL)
    free(rhnd->buf.data);
  if (rhnd->ip != NULL)
    free(rhnd->ip);
  if (rhnd != NULL)
    free(rhnd);
}

REDIS cr_new(void)
{
  REDIS rhnd;

  if ((rhnd = calloc(sizeof(cr_redis), 1)) == NULL)
    return NULL;
#if defined(CR_URING_AVAILABLE)
  rhnd->uring.ring_fd = -1;
#endif
  if ((rhnd->ip = malloc(32)) == NULL ||
      (rhnd->buf.data = malloc(CR_BUFFER_SIZE)) == NULL ||
      (rhnd->reply.multibulk.bulks = malloc(sizeof(char *)*CR_MULTIBULK_SIZE)) == NULL ||
      (rhnd->reply.multibulk.idxs = malloc(sizeof(int)*CR_MULTIBULK_SIZE)) == NULL) {
    cr_delete(rhnd);
    return NULL;
  }

  rhnd->buf.size = CR_BUFFER_SIZE;
  rhnd->reply.multibulk.size = CR_MULTIBULK_SIZE;

  return rhnd;
}

/* Send message that has been prepared in message buffer prior to the call
 * to this function. Wait and receive reply. */
static int cr_sendandreceive(REDIS rhnd, char recvtype)
{
  int rc;

  DEBUG("Sending message: len=%d, data=%s", rhnd->buf.len, rhnd->buf.data);

#if defined(CR_URING_AVAILABLE)
  if (rhnd->uring.poisoned)
    return CREDIS_ERR_SEND;
#endif

#if defined(CR_URING_AVAILABLE)
  if (rhnd->uring.active)
    rc = cr_uring_send(&rhnd->uring, rhnd->fd, rhnd->timeout,
                       rhnd->buf.data, rhnd->buf.len);
  else
    rc = cr_senddata(rhnd->fd, rhnd->timeout, rhnd->buf.data, rhnd->buf.len);
#else
  rc = cr_senddata(rhnd->fd, rhnd->timeout, rhnd->buf.data, rhnd->buf.len);
#endif

  if (rc != rhnd->buf.len) {
    if (rc < 0)
      return CREDIS_ERR_SEND;
    return CREDIS_ERR_TIMEOUT;
  }

  return cr_receivereply(rhnd, recvtype);
}

/* Prepare message buffer for sending using a printf()-style formatting. */
static int cr_sendfandreceive(REDIS rhnd, char recvtype, const char *format, ...)
{
  int rc;
  va_list ap;
  cr_buffer *buf = &(rhnd->buf);

#if defined(CR_URING_AVAILABLE)
  if (rhnd->uring.poisoned)
    return CREDIS_ERR_SEND;
#endif

  va_start(ap, format);
  rc = vsnprintf(buf->data, buf->size, format, ap);
  va_end(ap);

  if (rc < 0)
    return -1;

  if (rc >= buf->size) {
    DEBUG("truncated, get more memory and try again");
    if (cr_moremem(buf, rc - buf->size + 1))
      return CREDIS_ERR_NOMEM;

    va_start(ap, format);
    rc = vsnprintf(buf->data, buf->size, format, ap);
    va_end(ap);
  }

  buf->len = rc;

  return cr_sendandreceive(rhnd, recvtype);
}

void credis_close(REDIS rhnd)
{
#if defined(CR_URING_AVAILABLE)
  if (cr_uring_destroy(&rhnd->uring) != 0) {
    /* A pending kernel request may still reference the socket, the handle
     * buffer or the ring mappings.  Intentionally leak the entire handle
     * (consistent close policy) instead of closing/freeing memory the kernel
     * might still touch.  cr_uring_globally_disabled prevents later
     * connections from creating new rings, so this leak cannot recur on
     * every close. */
    cr_uring_globally_disabled = 1;
    DEBUG("credis_close leaking handle with undrained io_uring");
    return;
  }
#endif
  if (rhnd->fd != CREDIS_SOCK_INVALID)
#ifdef  _MSC_VER
    closesocket(rhnd->fd);
#else
    close(rhnd->fd);
#endif
  cr_delete(rhnd);
}

REDIS credis_connect(const char *host, int port, int timeout)
{
  credis_socket_t fd = CREDIS_SOCK_INVALID;
  int yes = 1;
  struct sockaddr_in sa;
  REDIS rhnd;
  int valid = 0;

  if ((rhnd = cr_new()) == NULL)
    return NULL;

  if (host == NULL)
    host = "127.0.0.1";
  if (port == 0)
    port = 6379;

  if ((fd = socket(AF_INET, SOCK_STREAM, 0)) == CREDIS_SOCK_INVALID ||
      setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes)) == -1 ||
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) == -1)
    goto error;

  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);
#ifdef WIN32
  sa.sin_addr.S_un.S_addr = inet_addr(host);
  if (sa.sin_addr.S_un.S_addr != 0) {
    valid = 1;
  }
#else
  valid = inet_aton(host, &sa.sin_addr);
#endif

  if (valid == 0) {
    struct hostent *he = gethostbyname(host);
    if (he == NULL)
      goto error;
    memcpy(&sa.sin_addr, he->h_addr, sizeof(struct in_addr));
  }

  /* The initial TCP connect intentionally remains the original blocking
   * connect(2); io_uring is optional and only started after it succeeds. */
  if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) == -1)
    goto error;

  strcpy(rhnd->ip, inet_ntoa(sa.sin_addr));
  rhnd->port = port;
  rhnd->fd = fd;
  rhnd->timeout = timeout;

#if defined(CR_URING_AVAILABLE)
  if (cr_uring_env_enabled() && !cr_uring_globally_disabled) {
    if (cr_uring_init(&rhnd->uring) != 0) {
      DEBUG("io_uring unavailable (%s), using select fallback", strerror(errno));
    } else if (cr_uring_probe(&rhnd->uring) != 0) {
      DEBUG("io_uring opcodes unsupported, using select fallback");
      /* Clean destroy when probe drained; if it could not, destroy keeps the
       * ring/buffers permanently leaked and marks the ring inactive. */
      cr_uring_destroy(&rhnd->uring);
    }
  }
#endif

  return rhnd;

 error:
  credis_close(rhnd);
  return NULL;
}

int credis_set(REDIS rhnd, const char *key, const char *val)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "SET %s %d\r\n%s\r\n",
                            key, strlen(val), val);
}

int credis_get(REDIS rhnd, const char *key, char **val)
{
  int rc = cr_sendfandreceive(rhnd, CR_BULK, "GET %s\r\n", key);

  if (rc == 0)
    if ((*val = rhnd->reply.bulk) == NULL)
      return -1;

  return rc;
}

int credis_getset(REDIS rhnd, const char *key, const char *set_val, char **get_val)
{
  int rc = cr_sendfandreceive(rhnd, CR_BULK, "GETSET %s %d\r\n%s\r\n",
                              key, strlen(set_val), set_val);

  if (rc == 0)
    if ((*get_val = rhnd->reply.bulk) == NULL)
      return -1;

  return rc;
}

int credis_ping(REDIS rhnd)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "PING\r\n");
}

int credis_auth(REDIS rhnd, const char *password)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "AUTH %s\r\n", password);
}

int cr_multikeybulkcommand(REDIS rhnd, const char *cmd, int keyc,
                           const char **keyv, char ***valv)
{
  cr_buffer *buf = &(rhnd->buf);
  int rc;

#if defined(CR_URING_AVAILABLE)
  if (rhnd->uring.poisoned)
    return CREDIS_ERR_SEND;
#endif

  buf->len = 0;
  if ((rc = cr_appendstr(buf, cmd, 0)) != 0)
    return rc;
  if ((rc = cr_appendstrarray(buf, keyc, keyv, 1)) != 0)
    return rc;
  if ((rc = cr_sendandreceive(rhnd, CR_MULTIBULK)) == 0) {
    *valv = rhnd->reply.multibulk.bulks;
    rc = rhnd->reply.multibulk.len;
  }

  return rc;
}

int cr_multikeystorecommand(REDIS rhnd, const char *cmd, const char *destkey,
                            int keyc, const char **keyv)
{
  cr_buffer *buf = &(rhnd->buf);
  int rc;

#if defined(CR_URING_AVAILABLE)
  if (rhnd->uring.poisoned)
    return CREDIS_ERR_SEND;
#endif

  buf->len = 0;
  if ((rc = cr_appendstr(buf, cmd, 0)) != 0)
    return rc;
  if ((rc = cr_appendstr(buf, destkey, 1)) != 0)
    return rc;
  if ((rc = cr_appendstrarray(buf, keyc, keyv, 1)) != 0)
    return rc;

  return cr_sendandreceive(rhnd, CR_INLINE);
}

int credis_mget(REDIS rhnd, int keyc, const char **keyv, char ***valv)
{
  return cr_multikeybulkcommand(rhnd, "MGET", keyc, keyv, valv);
}

int credis_setnx(REDIS rhnd, const char *key, const char *val)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "SETNX %s %d\r\n%s\r\n",
                              key, strlen(val), val);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = -1;

  return rc;
}

static int cr_incr(REDIS rhnd, int incr, int decr, const char *key, int *new_val)
{
  int rc = 0;

  if (incr == 1 || decr == 1)
    rc = cr_sendfandreceive(rhnd, CR_INT, "%s %s\r\n",
                            incr>0?"INCR":"DECR", key);
  else if (incr > 1 || decr > 1)
    rc = cr_sendfandreceive(rhnd, CR_INT, "%s %s %d\r\n",
                            incr>0?"INCRBY":"DECRBY", key, incr>0?incr:decr);

  if (rc == 0 && new_val != NULL)
    *new_val = rhnd->reply.integer;

  return rc;
}

int credis_incr(REDIS rhnd, const char *key, int *new_val)
{
  return cr_incr(rhnd, 1, 0, key, new_val);
}

int credis_decr(REDIS rhnd, const char *key, int *new_val)
{
  return cr_incr(rhnd, 0, 1, key, new_val);
}

int credis_incrby(REDIS rhnd, const char *key, int incr_val, int *new_val)
{
  return cr_incr(rhnd, incr_val, 0, key, new_val);
}

int credis_decrby(REDIS rhnd, const char *key, int decr_val, int *new_val)
{
  return cr_incr(rhnd, 0, decr_val, key, new_val);
}

int credis_exists(REDIS rhnd, const char *key)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "EXISTS %s\r\n", key);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = -1;

  return rc;
}

int credis_del(REDIS rhnd, const char *key)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "DEL %s\r\n", key);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = -1;

  return rc;
}

int credis_type(REDIS rhnd, const char *key)
{
  int rc = cr_sendfandreceive(rhnd, CR_INLINE, "TYPE %s\r\n", key);

  if (rc == 0) {
    char *t = rhnd->reply.bulk;
    if (!strcmp("string", t))
      rc = CREDIS_TYPE_STRING;
    else if (!strcmp("list", t))
      rc = CREDIS_TYPE_LIST;
    else if (!strcmp("set", t))
      rc = CREDIS_TYPE_SET;
    else
      rc = CREDIS_TYPE_NONE;
  }

  return rc;
}

int credis_keys(REDIS rhnd, const char *pattern, char **keyv, int len)
{
  int rc = cr_sendfandreceive(rhnd, CR_BULK, "KEYS %s\r\n", pattern);
  char *p = rhnd->reply.bulk;
  int i = 0;

  if (rc != 0) {
	return -1;
  }

  if (!*p) {
    return 0;
  }

  keyv[i++] = p;

  while ((p = strchr(p, ' ')) && (i < len)) {
    *p++ = '\0';
    keyv[i++] = p;
  }
  return i;
}

int credis_randomkey(REDIS rhnd, char **key)
{
  int rc = cr_sendfandreceive(rhnd, CR_INLINE, "RANDOMKEY\r\n");

  if (rc == 0)
    *key = rhnd->reply.line;

  return rc;
}

int credis_rename(REDIS rhnd, const char *key, const char *new_key_name)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "RENAME %s %s\r\n",
                            key, new_key_name);
}

int credis_renamenx(REDIS rhnd, const char *key, const char *new_key_name)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "RENAMENX %s %s\r\n",
                              key, new_key_name);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = -1;

  return rc;
}

int credis_dbsize(REDIS rhnd)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "DBSIZE\r\n");

  if (rc == 0)
    rc = rhnd->reply.integer;

  return rc;
}

int credis_expire(REDIS rhnd, const char *key, int secs)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "EXPIRE %s %d\r\n", key, secs);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = -1;

  return rc;
}

int credis_ttl(REDIS rhnd, const char *key)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "TTL %s\r\n", key);

  if (rc == 0)
    rc = rhnd->reply.integer;

  return rc;
}

int cr_push(REDIS rhnd, int left, const char *key, const char *val)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "%s %s %d\r\n%s\r\n",
                            left==1?"LPUSH":"RPUSH", key, strlen(val), val);
}

int credis_rpush(REDIS rhnd, const char *key, const char *val)
{
  return cr_push(rhnd, 0, key, val);
}

int credis_lpush(REDIS rhnd, const char *key, const char *val)
{
  return cr_push(rhnd, 1, key, val);
}

int credis_llen(REDIS rhnd, const char *key)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "LLEN %s\r\n", key);

  if (rc == 0)
    rc = rhnd->reply.integer;

  return rc;
}

int credis_lrange(REDIS rhnd, const char *key, int start, int end, char ***valv)
{
  int rc;

  if ((rc = cr_sendfandreceive(rhnd, CR_MULTIBULK, "LRANGE %s %d %d\r\n",
                               key, start, end)) == 0) {
    *valv = rhnd->reply.multibulk.bulks;
    rc = rhnd->reply.multibulk.len;
  }

  return rc;
}

int credis_ltrim(REDIS rhnd, const char *key, int start, int end)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "LTRIM %s %d %d\r\n",
                            key, start, end);
}

int credis_lindex(REDIS rhnd, const char *key, int index, char **val)
{
  int rc = cr_sendfandreceive(rhnd, CR_BULK, "LINDEX %s %d\r\n", key, index);

  if (rc == 0)
    if ((*val = rhnd->reply.bulk) == NULL)
      return -1;

  return rc;
}

int credis_lset(REDIS rhnd, const char *key, int index, const char *val)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "LSET %s %d %s\r\n", key, index, val);
}

int credis_lrem(REDIS rhnd, const char *key, int count, const char *val)
{
  return cr_sendfandreceive(rhnd, CR_INT, "LREM %s %d %d\r\n", key, count, val);
}

static int cr_pop(REDIS rhnd, int left, const char *key, char **val)
{
  int rc = cr_sendfandreceive(rhnd, CR_BULK, "%s %s\r\n",
                              left==1?"LPOP":"RPOP", key);

  if (rc == 0)
    if ((*val = rhnd->reply.bulk) == NULL)
      return -1;

  return rc;
}

int credis_lpop(REDIS rhnd, const char *key, char **val)
{
  return cr_pop(rhnd, 1, key, val);
}

int credis_rpop(REDIS rhnd, const char *key, char **val)
{
  return cr_pop(rhnd, 0, key, val);
}

int credis_select(REDIS rhnd, int index)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "SELECT %d\r\n", index);
}

int credis_move(REDIS rhnd, const char *key, int index)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "MOVE %s %d\r\n", key, index);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = -1;

  return rc;
}

int credis_flushdb(REDIS rhnd)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "FLUSHDB\r\n");
}

int credis_flushall(REDIS rhnd)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "FLUSHALL\r\n");
}

int credis_sort(REDIS rhnd, const char *query, char ***elementv)
{
  int rc;

  if ((rc = cr_sendfandreceive(rhnd, CR_MULTIBULK, "SORT %s\r\n", query)) == 0) {
    *elementv = rhnd->reply.multibulk.bulks;
    rc = rhnd->reply.multibulk.len;
  }

  return rc;
}

int credis_save(REDIS rhnd)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "SAVE\r\n");
}

int credis_bgsave(REDIS rhnd)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "BGSAVE\r\n");
}

int credis_lastsave(REDIS rhnd)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "LASTSAVE\r\n");

  if (rc == 0)
    rc = rhnd->reply.integer;

  return rc;
}

int credis_shutdown(REDIS rhnd)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "SHUTDOWN\r\n");
}

#define CR_NUMBER_OF_ITEMS 12

int credis_info(REDIS rhnd, REDIS_INFO *info)
{
  int rc = cr_sendfandreceive(rhnd, CR_BULK, "INFO\r\n");

  if (rc == 0) {
    char role[CREDIS_VERSION_STRING_SIZE];
    int items = sscanf(rhnd->reply.bulk,
                       "redis_version:%"CR_VERSION_STRING_SIZE_STR"s\r\n" \
                       "uptime_in_seconds:%d\r\n"                         \
                       "uptime_in_days:%d\r\n"                            \
                       "connected_clients:%d\r\n"                         \
                       "connected_slaves:%d\r\n"                          \
                       "used_memory:%u\r\n"                               \
                       "changes_since_last_save:%lld\r\n"                 \
                       "bgsave_in_progress:%d\r\n"                        \
                       "last_save_time:%d\r\n"                            \
                       "total_connections_received:%lld\r\n"              \
                       "total_commands_processed:%lld\r\n"                \
                       "role:%"CR_VERSION_STRING_SIZE_STR"s\r\n",
                       info->redis_version,
                       &(info->uptime_in_seconds),
                       &(info->uptime_in_days),
                       &(info->connected_clients),
                       &(info->connected_slaves),
                       &(info->used_memory),
                       &(info->changes_since_last_save),
                       &(info->bgsave_in_progress),
                       &(info->last_save_time),
                       &(info->total_connections_received),
                       &(info->total_commands_processed),
                       role);

    if (items != CR_NUMBER_OF_ITEMS)
      return CREDIS_ERR_PROTOCOL; /* not enough input items returned */

    info->role = ((role[0]=='m')?CREDIS_SERVER_MASTER:CREDIS_SERVER_SLAVE);
  }

  return rc;
}

int credis_monitor(REDIS rhnd)
{
  return cr_sendfandreceive(rhnd, CR_INLINE, "MONITOR\r\n");
}

int credis_slaveof(REDIS rhnd, const char *host, int port)
{
  if (host == NULL || port == 0)
    return cr_sendfandreceive(rhnd, CR_INLINE, "SLAVEOF no one\r\n");
  else
    return cr_sendfandreceive(rhnd, CR_INLINE, "SLAVEOF %s %d\r\n", host, port);
}

static int cr_setaddrem(REDIS rhnd, const char *cmd, const char *key, const char *member)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "%s %s %d\r\n%s\r\n",
                              cmd, key, strlen(member), member);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = 1;

  return rc;
}

int credis_sadd(REDIS rhnd, const char *key, const char *member)
{
  return cr_setaddrem(rhnd, "SADD", key, member);
}

int credis_srem(REDIS rhnd, const char *key, const char *member)
{
  return cr_setaddrem(rhnd, "SREM", key, member);
}

int credis_spop(REDIS rhnd, const char *key, char **member)
{
  int rc = cr_sendfandreceive(rhnd, CR_BULK, "SPOP %s\r\n", key);

  if (rc == 0)
    if ((*member = rhnd->reply.bulk) == NULL)
      rc = -1;

  return rc;
}

int credis_smove(REDIS rhnd, const char *sourcekey, const char *destkey,
                 const char *member)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "SMOVE %s %s %s\r\n",
                              sourcekey, destkey, member);

  if (rc == 0)
    if (rhnd->reply.integer == 0)
      rc = -1;

  return rc;
}

int credis_scard(REDIS rhnd, const char *key)
{
  int rc = cr_sendfandreceive(rhnd, CR_INT, "SCARD %s\r\n", key);

  if (rc == 0)
    rc = rhnd->reply.integer;

  return rc;
}

int credis_sinter(REDIS rhnd, int keyc, const char **keyv, char ***members)
{
  return cr_multikeybulkcommand(rhnd, "SINTER", keyc, keyv, members);
}

int credis_sunion(REDIS rhnd, int keyc, const char **keyv, char ***members)
{
  return cr_multikeybulkcommand(rhnd, "SUNION", keyc, keyv, members);
}

int credis_sdiff(REDIS rhnd, int keyc, const char **keyv, char ***members)
{
  return cr_multikeybulkcommand(rhnd, "SDIFF", keyc, keyv, members);
}

int credis_sinterstore(REDIS rhnd, const char *destkey, int keyc, const char **keyv)
{
  return cr_multikeystorecommand(rhnd, "SINTERSTORE", destkey, keyc, keyv);
}

int credis_sunionstore(REDIS rhnd, const char *destkey, int keyc, const char **keyv)
{
  return cr_multikeystorecommand(rhnd, "SUNIONSTORE", destkey, keyc, keyv);
}

int credis_sdiffstore(REDIS rhnd, const char *destkey, int keyc, const char **keyv)
{
  return cr_multikeystorecommand(rhnd, "SDIFFSTORE", destkey, keyc, keyv);
}

int credis_sismember(REDIS rhnd, const char *key, const char *member)
{
  return cr_setaddrem(rhnd, "SISMEMBER", key, member);
}

int credis_smembers(REDIS rhnd, const char *key, char ***members)
{
  return cr_multikeybulkcommand(rhnd, "SMEMBERS", 1, &key, members);
}
