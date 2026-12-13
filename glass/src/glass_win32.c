/* Windows adapter: 64-byte aligned buffers and a persistent row pool. The
 * material core stays platform independent; this file is the only place that
 * includes windows.h.
 *
 * The pool lives for the process: a job publishes its row callback and a
 * generation counter, every worker takes chunks until the rows are exhausted,
 * and the last worker wakes the caller. Nothing is allocated per job, so a
 * paint does not create thread-pool work items, and the caller waits until
 * every worker has left the job before it returns.
 */
#if defined(_WIN32)

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include "glass.h"

#include <malloc.h>
#include <windows.h>

static void *win32_allocate(void *context, size_t bytes) {
  (void)context;
  return _aligned_malloc(bytes ? bytes : 1, 64);
}

static void win32_release(void *context, void *pointer) {
  (void)context;
  _aligned_free(pointer);
}

static SRWLOCK pool_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE pool_work = CONDITION_VARIABLE_INIT;
static CONDITION_VARIABLE pool_done = CONDITION_VARIABLE_INIT;
static unsigned pool_generation;
static int pool_active;
static int pool_quit;
static int pool_threads = 1;
static const void *pool_job;
static void (*pool_process)(void *job, int row);
static int pool_rows, pool_chunk;
static volatile LONG pool_next;
static INIT_ONCE pool_once = INIT_ONCE_STATIC_INIT;

static DWORD WINAPI pool_worker(void *parameter) {
  (void)parameter;
  unsigned seen = 0;
  AcquireSRWLockExclusive(&pool_lock);
  for (;;) {
    while (!pool_quit && pool_generation == seen)
      SleepConditionVariableSRW(&pool_work, &pool_lock, INFINITE, 0);
    if (pool_quit) break;
    seen = pool_generation;
    const void *job = pool_job;
    void (*process)(void *, int) = pool_process;
    int rows = pool_rows, chunk = pool_chunk;
    ReleaseSRWLockExclusive(&pool_lock);
    for (;;) {
      int index = (int)InterlockedIncrement(&pool_next) - 1;
      int start = index * chunk;
      if (start >= rows) break;
      int end = start + chunk;
      if (end > rows) end = rows;
      for (int row = start; row < end; row++) process((void *)job, row);
    }
    AcquireSRWLockExclusive(&pool_lock);
    pool_active--;
    if (pool_active == 0) WakeAllConditionVariable(&pool_done);
  }
  ReleaseSRWLockExclusive(&pool_lock);
  return 0;
}

static BOOL CALLBACK start_pool(PINIT_ONCE once, PVOID parameter, PVOID *context) {
  (void)once;
  (void)parameter;
  (void)context;
  int threads = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
  if (threads < 1) threads = 1;
  if (threads > 8) threads = 8;
  int created = 0;
  for (int i = 0; i < threads; i++) {
    if (CreateThread(NULL, 0, pool_worker, NULL, 0, NULL)) created++;
  }
  pool_threads = created;
  return TRUE;
}

static void win32_rows(void *context, int rows,
                       void (*process)(void *job, int row), void *job) {
  (void)context;
  if (rows <= 0 || !process) return;
  InitOnceExecuteOnce(&pool_once, start_pool, NULL, NULL);
  if (pool_threads <= 1 || rows < 4) {
    for (int row = 0; row < rows; row++) process(job, row);
    return;
  }
  AcquireSRWLockExclusive(&pool_lock);
  pool_job = job;
  pool_process = process;
  pool_rows = rows;
  pool_chunk = rows / (pool_threads * 4);
  if (pool_chunk < 1) pool_chunk = 1;
  pool_next = 0;
  pool_active = pool_threads;
  pool_generation++;
  WakeAllConditionVariable(&pool_work);
  while (pool_active > 0)
    SleepConditionVariableSRW(&pool_done, &pool_lock, INFINITE, 0);
  ReleaseSRWLockExclusive(&pool_lock);
}

static const GlassAdapter win32_adapter = {NULL, win32_allocate, win32_release,
                                           win32_rows};

const GlassAdapter *glass_adapter_win32(void) { return &win32_adapter; }

#endif /* _WIN32 */
