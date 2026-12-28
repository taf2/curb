/* curb_multi.c - Curl multi mode
 * Copyright (c)2008 Todd A. Fisher.
 * Licensed under the Ruby License. See LICENSE for details.
 *
 */
#include "curb_config.h"
#include <ruby.h>
#ifdef HAVE_RUBY_IO_H
#include <ruby/io.h>
#endif
#ifdef HAVE_RUBY_ST_H
  #include <ruby/st.h>
#else
  #include <st.h>
#endif

#ifdef HAVE_RB_THREAD_CALL_WITHOUT_GVL
  #include <ruby/thread.h>
#endif
#ifdef HAVE_RUBY_FIBER_SCHEDULER_H
  #include <ruby/fiber/scheduler.h>
#endif

#include "curb_easy.h"
#include "curb_errors.h"
#include "curb_postfield.h"
#include "curb_multi.h"

#include <errno.h>
#include <fcntl.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#else
#include <unistd.h>
#endif
#ifdef HAVE_PTHREAD_ATFORK
#include <pthread.h>
#endif
#endif
#include <limits.h>
#include <stdint.h>
#include <stdarg.h>

/*
 * Optional socket-action debug logging. Enabled by defining CURB_SOCKET_DEBUG=1
 * at compile time (e.g. via environment variable passed to extconf.rb).
 */
#ifndef CURB_SOCKET_DEBUG
#define CURB_SOCKET_DEBUG 0
#endif
#if !CURB_SOCKET_DEBUG
#define curb_debugf(...) ((void)0)
#endif

#ifdef RBIMPL_ATTR_MAYBE_UNUSED
#define CURB_MAYBE_UNUSED_DECL RBIMPL_ATTR_MAYBE_UNUSED()
#else
#define CURB_MAYBE_UNUSED_DECL
#endif

/* Older rubies do not define UNDEF_P. */
#ifndef UNDEF_P
#define UNDEF_P(obj) ((VALUE)(obj) == Qundef)
#endif

#ifdef _WIN32
  // for O_RDWR and O_BINARY
  #include <fcntl.h>
#endif

/*
 * Prefer curl_multi_poll for the blocking perform loop: it uses poll(), so it
 * has no FD_SETSIZE limit (select-based waiting cannot see sockets numbered
 * above 1024 and degrades to fixed sleeps), and curl_multi_wakeup lets the
 * unblocking function end the wait immediately for Thread#raise, Thread#kill
 * and signal delivery.
 */
#if defined(HAVE_CURL_MULTI_POLL) && defined(HAVE_CURL_MULTI_WAKEUP) && defined(HAVE_RB_THREAD_CALL_WITHOUT_GVL)
#define CURB_USE_MULTI_POLL 1
#endif

#ifdef CURB_USE_MULTI_POLL
struct multi_poll_args {
  CURLM *handle;
  int timeout_ms;
  int numfds;
  CURLMcode code;
};

static void *curb_multi_poll_without_gvl(void *p) {
  struct multi_poll_args *args = p;
  args->code = curl_multi_poll(args->handle, NULL, 0, args->timeout_ms, &args->numfds);
  return NULL;
}

/* Unblocking function: curl_multi_wakeup is safe to call from another thread
 * while curl_multi_poll is blocked on the same handle. A wakeup that arrives
 * after the poll returned only makes the next poll return early once. */
static void curb_multi_poll_ubf(void *handle) {
  curl_multi_wakeup((CURLM *)handle);
}

/* Combined off-GVL driver for pure-C transfers (rbcm->ruby_io_callbacks == 0).
 * Running curl_multi_perform + curl_multi_poll together inside one
 * rb_thread_call_without_gvl call avoids reacquiring the GVL between sending
 * a request, polling for the reply, and reading the response (which otherwise
 * incurs up to three 100ms thread time slices beside a CPU-bound Ruby thread).
 */
struct multi_drive_gvl_args {
  CURLM *handle;
  int *still_running;
  int active_count;
  long default_timeout_ms;
  int single_step; /* 1 when a block is given: do at most one poll+perform */
  int poll_first;  /* 1 when entering from the loop (poll then perform) */
  volatile int unblocked;
  CURLMcode code;
};

static int curb_multi_drive_unblocked(struct multi_drive_gvl_args *args) {
#if defined(__ATOMIC_ACQUIRE)
  return __atomic_load_n(&args->unblocked, __ATOMIC_ACQUIRE);
#else
  return args->unblocked;
#endif
}

static void curb_multi_drive_ubf(void *p) {
  struct multi_drive_gvl_args *args = (struct multi_drive_gvl_args *)p;
#if defined(__ATOMIC_RELEASE)
  __atomic_store_n(&args->unblocked, 1, __ATOMIC_RELEASE);
#else
  args->unblocked = 1;
#endif
  curl_multi_wakeup(args->handle);
}

static void *curb_multi_drive_without_gvl(void *p) {
  struct multi_drive_gvl_args *args = (struct multi_drive_gvl_args *)p;
  CURLMcode mcode = CURLM_OK;
  int first = 1;

  for (;;) {
    if (!first || !args->poll_first) {
      do {
        mcode = curl_multi_perform(args->handle, args->still_running);
      } while (mcode == CURLM_CALL_MULTI_PERFORM);
      if (mcode != CURLM_OK) {
        args->code = mcode;
        return NULL;
      }
      if (*args->still_running == 0 || *args->still_running < args->active_count) {
        args->code = CURLM_OK;
        return NULL;
      }
      if (args->single_step || curb_multi_drive_unblocked(args)) {
        args->code = CURLM_OK;
        return NULL;
      }
    }
    first = 0;

    if (curb_multi_drive_unblocked(args)) {
      args->code = CURLM_OK;
      return NULL;
    }

    long timeout_ms = -1;
#ifdef HAVE_CURL_MULTI_TIMEOUT
    mcode = curl_multi_timeout(args->handle, &timeout_ms);
    if (mcode != CURLM_OK) {
      args->code = mcode;
      return NULL;
    }
#endif
    if (timeout_ms == 0) {
      continue;
    }
    if (timeout_ms < 0 || timeout_ms > args->default_timeout_ms) {
      timeout_ms = args->default_timeout_ms;
    }

    {
      int numfds = 0;
      int wait_ms = timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms;
      mcode = curl_multi_poll(args->handle, NULL, 0, wait_ms, &numfds);
      if (mcode != CURLM_OK) {
        args->code = mcode;
        return NULL;
      }
    }

    if (curb_multi_drive_unblocked(args)) {
      args->code = CURLM_OK;
      return NULL;
    }
  }
}
#endif

#if defined(HAVE_CURL_MULTI_WAIT) && !defined(HAVE_RB_THREAD_FD_SELECT) && !defined(CURB_USE_MULTI_POLL)
struct wait_args {
  CURLM *handle;
  long timeout_ms;
  int numfds;
};
static void *curl_multi_wait_wrapper(void *p) {
  struct wait_args *args = p;
  CURLMcode code = curl_multi_wait(args->handle, NULL, 0, args->timeout_ms, &args->numfds);
  return (void *)(intptr_t)code;
}
#endif

static VALUE cRubyFiber;
static VALUE cRubyRactor;
static ID id_fiber_blocking_p;
static ID id_fiber_scheduler;
static ID id_kernel_sleep;
static ID id_io_wait;
static ID id_ractor_current;
static ID id_ractor_aref;
static ID id_ractor_aset;
static ID id_ractor_default_timeout_key;
static ID id_ractor_autoclose_key;

/*
 * Ruby 3.0 introduced the Fiber scheduler at the Ruby level, but did not ship
 * the public ruby/fiber/scheduler.h C API. Use the public C entry points when
 * available and otherwise dispatch through Fiber and the scheduler object.
 */
static VALUE curb_fiber_scheduler_current(void) {
#if defined(HAVE_RB_FIBER_SCHEDULER_CURRENT)
  return rb_fiber_scheduler_current();
#else
  VALUE scheduler;

  if (!rb_respond_to(cRubyFiber, id_fiber_scheduler)) return Qnil;

  scheduler = rb_funcall(cRubyFiber, id_fiber_scheduler, 0);
  if (NIL_P(scheduler)) return Qnil;

  /* Fiber.scheduler returns the thread scheduler even from a blocking fiber,
   * while rb_fiber_scheduler_current returns nil there. Match the latter so
   * ordinary blocking fibers keep using the legacy multi loop. */
  if (rb_respond_to(cRubyFiber, id_fiber_blocking_p) &&
      RTEST(rb_funcall(cRubyFiber, id_fiber_blocking_p, 0))) {
    return Qnil;
  }

  return scheduler;
#endif
}

static VALUE curb_fiber_scheduler_kernel_sleep(VALUE scheduler, VALUE timeout) {
#if defined(HAVE_RB_FIBER_SCHEDULER_KERNEL_SLEEP)
  return rb_fiber_scheduler_kernel_sleep(scheduler, timeout);
#else
  return rb_funcall(scheduler, id_kernel_sleep, 1, timeout);
#endif
}

static VALUE curb_fiber_scheduler_io_wait(VALUE scheduler, VALUE io, VALUE events, VALUE timeout) {
#if defined(HAVE_RB_FIBER_SCHEDULER_IO_WAIT)
  return rb_fiber_scheduler_io_wait(scheduler, io, events, timeout);
#else
  return rb_funcall(scheduler, id_io_wait, 3, io, events, timeout);
#endif
}

/*
 * Sleep for the given interval without stalling sibling fibers: when the
 * current fiber runs under a fiber scheduler, wait via the scheduler's
 * kernel_sleep hook. rb_thread_fd_select(0, ...) and rb_thread_wait_for are
 * thread-level waits that never consult the scheduler, so they are only used
 * when no scheduler is active.
 */
static void curb_multi_scheduler_sleep(struct timeval *tv) {
  VALUE scheduler = curb_fiber_scheduler_current();
  if (scheduler != Qnil) {
    curb_fiber_scheduler_kernel_sleep(scheduler, rb_float_new((double)tv->tv_sec + ((double)tv->tv_usec / 1e6)));
    return;
  }
#ifdef HAVE_RB_THREAD_FD_SELECT
  {
    struct timeval tv_sleep = *tv;
    rb_thread_fd_select(0, NULL, NULL, NULL, &tv_sleep);
  }
#else
  rb_thread_wait_for(*tv);
#endif
}

/* Yield a nonblocking fiber without changing legacy behavior when no
 * scheduler is active. */
static void curb_multi_scheduler_yield(void) {
  VALUE scheduler = curb_fiber_scheduler_current();
  if (scheduler != Qnil) {
    curb_fiber_scheduler_kernel_sleep(scheduler, INT2FIX(0));
  }
}

extern VALUE mCurl;
static ID idCall;
static ID idRequests;
static ID idClosedP;
static ID idFlush;
static ID idForFd;
static ID idAutocloseEq;
static ID idAutoclose;
static ID idMessage;
static ID idBacktrace;
static ID idSetBacktrace;
static ID idRemoveIvar;
static VALUE sym_complete_proc;
static VALUE sym_success_proc;
static VALUE sym_failure_proc;
static VALUE sym_redirect_proc;
static VALUE sym_missing_proc;
static VALUE sym_stderr_io;
static VALUE sym_autoclose;
static VALUE str_mode_r;
static ID id_requests_ivar;
static ID id_deferred_exception_ivar;
static ID id_deferred_exception_source_id_ivar;
static ID id_native_safety_signatures_ivar;

#ifdef RDOC_NEVER_DEFINED
  mCurl = rb_define_module("Curl");
#endif

VALUE cCurlMulti;

static long cCurlMutiDefaulttimeout = 100; /* milliseconds */
static char cCurlMutiAutoClose = 0;

/* Ruby 3.0+ provides storage owned by the current Ractor. Keep configurable
 * defaults there so separate Ractors never race on process-global C values.
 * Rubies without Ractor retain the historical process-wide settings. */
static VALUE curb_multi_ractor_setting(ID key) {
  VALUE current;

  if (NIL_P(cRubyRactor)) return Qundef;
  current = rb_funcall(cRubyRactor, id_ractor_current, 0);
  return rb_funcall(current, id_ractor_aref, 1, ID2SYM(key));
}

static void curb_multi_set_ractor_setting(ID key, VALUE value) {
  VALUE current = rb_funcall(cRubyRactor, id_ractor_current, 0);
  rb_funcall(current, id_ractor_aset, 2, ID2SYM(key), value);
}

static long curb_multi_default_timeout(void) {
  VALUE value = curb_multi_ractor_setting(id_ractor_default_timeout_key);
  return (UNDEF_P(value) || NIL_P(value)) ? cCurlMutiDefaulttimeout : NUM2LONG(value);
}

static int curb_multi_autoclose_enabled(void) {
  VALUE value = curb_multi_ractor_setting(id_ractor_autoclose_key);
  return (UNDEF_P(value) || NIL_P(value)) ? cCurlMutiAutoClose == 1 : RTEST(value);
}

static void rb_curl_mutli_handle_complete(VALUE self, CURL *easy_handle, int result);
static void rb_curl_multi_remove(ruby_curl_multi *rbcm, VALUE easy);
static void rb_curl_multi_read_info(VALUE self, CURLM *mptr);
static void rb_curl_multi_run(VALUE self, ruby_curl_multi *rbcm, int *still_running);

static int detach_easy_entry(st_data_t key, st_data_t val, st_data_t arg);
static void rb_curl_multi_detach_all(ruby_curl_multi *rbcm);
static void curl_multi_mark(void *ptr);
#ifdef HAVE_RB_GC_LOCATION
static void curl_multi_compact(void *ptr);
#endif
static void ruby_curl_multi_ensure_handle(VALUE self, ruby_curl_multi *rbcm);
static int rb_curl_multi_has_easy(ruby_curl_multi *rbcm, ruby_curl_easy *rbce);
void rb_curl_multi_remove_request_reference(VALUE self, VALUE easy);
static VALUE ruby_curl_multi_mark_closed(VALUE self);
static VALUE ruby_curl_multi_alloc(VALUE klass);
static VALUE ruby_curl_multi_initialize(VALUE self);
static VALUE ruby_curl_multi_perform_impl(int argc, VALUE *argv, VALUE self);
#if defined(HAVE_CURL_MULTI_SOCKET_ACTION) && defined(HAVE_CURLMOPT_SOCKETFUNCTION) && defined(HAVE_CURLMOPT_TIMERFUNCTION) && defined(HAVE_RB_THREAD_FD_SELECT) && !defined(_WIN32)
static VALUE ruby_curl_multi_socket_perform_impl(int argc, VALUE *argv, VALUE self);
#endif

static ruby_curl_multi *ruby_curl_multi_pointer_if_compatible(VALUE multi_val) {
  if (NIL_P(multi_val) || !RB_TYPE_P(multi_val, T_DATA)) {
    return NULL;
  }

#if defined(RTYPEDDATA_P) && defined(RTYPEDDATA_TYPE) && defined(RTYPEDDATA_DATA)
  if (!RTYPEDDATA_P(multi_val)) {
    return NULL;
  }

  if (RTYPEDDATA_TYPE(multi_val) != &ruby_curl_multi_data_type) {
    return NULL;
  }

  return (ruby_curl_multi *)RTYPEDDATA_DATA(multi_val);
#else
  if (!rb_typeddata_is_kind_of(multi_val, &ruby_curl_multi_data_type)) {
    return NULL;
  }

  return DATA_PTR(multi_val);
#endif
}

static VALUE callback_exception(VALUE did_raise, VALUE exception) {
  // TODO: we could have an option to enable exception reporting
/*  VALUE ret = rb_funcall(exception, rb_intern("message"), 0);
  VALUE trace = rb_funcall(exception, rb_intern("backtrace"), 0);
  if (RB_TYPE_P(trace, T_ARRAY) && RARRAY_LEN(trace) > 0) {
    printf("we got an exception: %s:%d\n", StringValueCStr(ret), RARRAY_LEN(trace));
    VALUE sep = rb_str_new_cstr("\n");
    VALUE trace_lines = rb_ary_join(trace, sep);
    if (RB_TYPE_P(trace_lines, T_STRING)) {
      printf("%s\n", StringValueCStr(trace_lines));
    } else {
      printf("trace is not a string??\n");
    }
  } else {
    printf("we got an exception: %s\nno stack available\n", StringValueCStr(ret));
  }
  */
  VALUE *raised_slot = (VALUE *)did_raise;
  if (raised_slot) {
    *raised_slot = exception;
  }
  return exception;
}

static VALUE take_easy_callback_error_if_any(VALUE easy) {
  ruby_curl_easy *rbce = NULL;

  if (NIL_P(easy) || !RB_TYPE_P(easy, T_DATA)) {
    return Qnil;
  }

  TypedData_Get_Struct(easy, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  return rb_curl_easy_take_callback_error(rbce);
}

static VALUE build_aborted_by_callback_exception(VALUE exception) {
  VALUE message = rb_funcall(exception, idMessage, 0);
  VALUE aborted_exception = rb_exc_new_str(eCurlErrAbortedByCallback, message);
  VALUE backtrace = rb_funcall(exception, idBacktrace, 0);
  rb_funcall(aborted_exception, idSetBacktrace, 1, backtrace);
  return aborted_exception;
}

static void stash_multi_exception_if_unset(VALUE self, VALUE exception, VALUE source_easy) {
  if (rb_ivar_defined(self, id_deferred_exception_ivar)) {
    return;
  }

  rb_ivar_set(self, id_deferred_exception_ivar, exception);
  if (!NIL_P(source_easy)) {
    rb_ivar_set(self, id_deferred_exception_source_id_ivar, rb_obj_id(source_easy));
  }
}

static void clear_multi_deferred_exception_source_id_if_any(VALUE self) {
  if (rb_ivar_defined(self, id_deferred_exception_source_id_ivar)) {
    rb_funcall(self, idRemoveIvar, 1, ID2SYM(id_deferred_exception_source_id_ivar));
  }
}

static VALUE clear_multi_deferred_exception_if_any(VALUE self) {
  VALUE exception = Qnil;

  if (rb_ivar_defined(self, id_deferred_exception_ivar)) {
    exception = rb_funcall(self, idRemoveIvar, 1, ID2SYM(id_deferred_exception_ivar));
  }

  return exception;
}

static void rb_curl_multi_yield_if_given(VALUE self, VALUE block) {
  if (block == Qnil) {
    return;
  }

  rb_funcall(block, idCall, 1, self);
}

static void raise_multi_deferred_exception_if_idle(VALUE self) {
  ruby_curl_multi *rbcm = NULL;

  if (!rb_ivar_defined(self, id_deferred_exception_ivar)) {
    return;
  }

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  if (rbcm && rbcm->active > 0) {
    return;
  }

  VALUE exception = clear_multi_deferred_exception_if_any(self);
  rb_exc_raise(exception);
}

static VALUE take_status_callback_exception_if_any(VALUE *raised_slot) {
  VALUE exception = raised_slot ? *raised_slot : Qnil;

  if (!NIL_P(exception)) {
    *raised_slot = Qnil;
    return build_aborted_by_callback_exception(exception);
  }

  return Qnil;
}

static void raise_completion_callback_error_if_any(VALUE *raised_slot, VALUE easy_callback_error) {
  if (!NIL_P(easy_callback_error)) {
    rb_exc_raise(easy_callback_error);
  }

  VALUE exception = take_status_callback_exception_if_any(raised_slot);
  if (!NIL_P(exception)) {
    rb_exc_raise(exception);
  }
}

struct multi_handle_complete_args {
  VALUE self;
  CURL *easy_handle;
  int result;
};

static VALUE rb_curl_mutli_handle_complete_protected(VALUE argp) {
  struct multi_handle_complete_args *args = (struct multi_handle_complete_args *)argp;
  rb_curl_mutli_handle_complete(args->self, args->easy_handle, args->result);
  return Qnil;
}

#ifndef _WIN32
/*
 * Track fork boundaries so a CURLM* created in a parent process is never
 * touched or passed to curl_multi_cleanup() in a forked child. Modern libcurl
 * builds (8.x with Curl_thrdpool) keep background resolver worker threads and
 * condition variables on the multi handle; those threads do not survive fork(),
 * causing curl_multi_cleanup() in the child to deadlock indefinitely in
 * Curl_thrdpool_destroy() / pthread_cond_wait(), and closing pooled TLS
 * connections would send TLS close_notify on sockets shared with the parent.
 *
 * When pthread_atfork() is available, hot paths compare a single static
 * generation counter with zero syscalls; cold paths (close/free/init/detach)
 * also verify getpid() so raw syscall forks are covered too.
 *
 * Inherited TCP/TLS connection sockets tracked via CURLOPT_OPENSOCKETFUNCTION
 * are verified via fstat() (S_ISSOCK, st_dev, st_ino) and closed directly via
 * close() so prefork workers do not retain parent connection descriptors.
 */
static volatile unsigned long curb_fork_generation = 1;

#ifdef HAVE_PTHREAD_ATFORK
static void curb_multi_atfork_child(void) {
  unsigned long next = curb_fork_generation + 1;
  curb_fork_generation = next ? next : 1;
}
#endif

typedef struct curb_abandoned_handle_node {
  void *ptr;
  struct curb_abandoned_handle_node *next;
} curb_abandoned_handle_node;

static curb_abandoned_handle_node *curb_abandoned_fork_handles = NULL;
#endif

/*
 * Keep pointers to abandoned pre-fork libcurl handles reachable from a static
 * root so leak detectors (e.g. Valgrind --trace-children=yes
 * --show-leak-kinds=definite) classify them as still-reachable rather than
 * definitely lost.
 */
void rb_curl_multi_abandon_inherited_ptr(void *ptr) {
#ifndef _WIN32
  curb_abandoned_handle_node *node;
  if (!ptr) {
    return;
  }
  node = (curb_abandoned_handle_node *)malloc(sizeof(*node));
  if (!node) {
    return;
  }
  node->ptr = ptr;
#if defined(__ATOMIC_ACQ_REL)
  {
    curb_abandoned_handle_node *head =
      __atomic_load_n(&curb_abandoned_fork_handles, __ATOMIC_RELAXED);
    do {
      node->next = head;
    } while (!__atomic_compare_exchange_n(&curb_abandoned_fork_handles, &head, node, 1,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
  }
#elif defined(__GNUC__) || defined(__clang__)
  for (;;) {
    curb_abandoned_handle_node *head = curb_abandoned_fork_handles;
    node->next = head;
    if (__sync_bool_compare_and_swap(&curb_abandoned_fork_handles, head, node)) {
      break;
    }
  }
#else
  node->next = curb_abandoned_fork_handles;
  curb_abandoned_fork_handles = node;
#endif
#else
  (void)ptr;
#endif
}

#ifndef _WIN32
static inline int curb_multi_inherited_fast(const ruby_curl_multi *rbcm) {
  if (!rbcm || !rbcm->handle) {
    return 0;
  }
#ifdef HAVE_PTHREAD_ATFORK
  return rbcm->fork_generation != curb_fork_generation;
#else
  return rbcm->owner_pid != 0 && rbcm->owner_pid != getpid();
#endif
}

static int curb_multi_inherited_strict(const ruby_curl_multi *rbcm) {
  if (!rbcm || !rbcm->handle) {
    return 0;
  }
#ifdef HAVE_PTHREAD_ATFORK
  if (rbcm->fork_generation != curb_fork_generation) {
    return 1;
  }
#endif
  return rbcm->owner_pid != 0 && rbcm->owner_pid != getpid();
}

/* Pure-C (GVL-free safe) socket tracking for fork-safe descriptor cleanup.
 * Each socket opened by an easy handle on this multi is recorded with its
 * (st_dev, st_ino) from fstat() so a forked child can verify the descriptor
 * still refers to the exact inherited socket before closing it. */
void rb_curl_multi_track_socket(ruby_curl_multi *rbcm, int sockfd) {
  struct stat st;
  size_t i;

  if (!rbcm || sockfd < 0) {
    return;
  }
  if (fstat(sockfd, &st) != 0 || !S_ISSOCK(st.st_mode)) {
    return;
  }

  for (i = 0; i < rbcm->tracked_sockets_len; i++) {
    if (rbcm->tracked_sockets[i].fd == sockfd) {
      rbcm->tracked_sockets[i].dev = st.st_dev;
      rbcm->tracked_sockets[i].ino = st.st_ino;
      return;
    }
  }

  if (rbcm->tracked_sockets_len == rbcm->tracked_sockets_cap) {
    /* Compact out sockets libcurl already closed before growing the array. */
    size_t write_idx = 0;
    for (i = 0; i < rbcm->tracked_sockets_len; i++) {
      struct stat cur;
      curb_tracked_socket *entry = &rbcm->tracked_sockets[i];
      if (fstat(entry->fd, &cur) == 0 && S_ISSOCK(cur.st_mode) &&
          cur.st_dev == entry->dev && cur.st_ino == entry->ino) {
        if (write_idx != i) {
          rbcm->tracked_sockets[write_idx] = *entry;
        }
        write_idx++;
      }
    }
    rbcm->tracked_sockets_len = write_idx;
  }

  if (rbcm->tracked_sockets_len == rbcm->tracked_sockets_cap) {
    size_t new_cap = rbcm->tracked_sockets_cap ? rbcm->tracked_sockets_cap * 2 : 8;
    curb_tracked_socket *grown = (curb_tracked_socket *)realloc(
      rbcm->tracked_sockets, new_cap * sizeof(curb_tracked_socket)
    );
    if (!grown) {
      return;
    }
    rbcm->tracked_sockets = grown;
    rbcm->tracked_sockets_cap = new_cap;
  }

  rbcm->tracked_sockets[rbcm->tracked_sockets_len].fd = sockfd;
  rbcm->tracked_sockets[rbcm->tracked_sockets_len].dev = st.st_dev;
  rbcm->tracked_sockets[rbcm->tracked_sockets_len].ino = st.st_ino;
  rbcm->tracked_sockets_len++;
}

static void curb_multi_close_tracked_sockets(ruby_curl_multi *rbcm) {
  size_t i;
  if (!rbcm) {
    return;
  }
  for (i = 0; i < rbcm->tracked_sockets_len; i++) {
    curb_tracked_socket *entry = &rbcm->tracked_sockets[i];
    struct stat st;
    if (entry->fd >= 0 &&
        fstat(entry->fd, &st) == 0 &&
        S_ISSOCK(st.st_mode) &&
        st.st_dev == entry->dev &&
        st.st_ino == entry->ino) {
      close(entry->fd);
    }
  }
  rbcm->tracked_sockets_len = 0;
}

static void curb_multi_free_tracked_sockets(ruby_curl_multi *rbcm) {
  if (rbcm && rbcm->tracked_sockets) {
    free(rbcm->tracked_sockets);
    rbcm->tracked_sockets = NULL;
  }
  if (rbcm) {
    rbcm->tracked_sockets_len = 0;
    rbcm->tracked_sockets_cap = 0;
  }
}
#else
static inline int curb_multi_inherited_fast(const ruby_curl_multi *rbcm) {
  (void)rbcm;
  return 0;
}

static inline int curb_multi_inherited_strict(const ruby_curl_multi *rbcm) {
  (void)rbcm;
  return 0;
}
#endif

int rb_curl_multi_same_process(void *rbcm_ptr) {
  ruby_curl_multi *rbcm = (ruby_curl_multi *)rbcm_ptr;
  if (!rbcm) {
    return 1;
  }
  return !curb_multi_inherited_strict(rbcm);
}

static int detach_easy_entry(st_data_t key, st_data_t val, st_data_t arg) {
  ruby_curl_multi *rbcm = (ruby_curl_multi *)arg;
  ruby_curl_easy *rbce = (ruby_curl_easy *)key;
  (void)val;

  if (!rbce) {
    return ST_CONTINUE;
  }

  if (rbcm && rbcm->handle && rbce->curl) {
    if (rb_curl_multi_same_process(rbcm)) {
      curl_multi_remove_handle(rbcm->handle, rbce->curl);
    } else {
      rbce->inherited_multi_attached = 1;
    }
  }

  if (rbce->attached_multi == rbcm) {
    rbce->attached_multi = NULL;
  }
  rbce->multi_counted_ruby_io_callbacks = 0;
  rbce->multi = Qnil;

  return ST_CONTINUE;
}

void rb_curl_multi_sync_easy_callbacks(ruby_curl_multi *rbcm, void *rbce_ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)rbce_ptr;
  if (!rbcm || !rbce || rbce->attached_multi != rbcm) {
    return;
  }
  if (rbce->has_ruby_io_callbacks && !rbce->multi_counted_ruby_io_callbacks) {
    rbcm->ruby_io_callbacks++;
    rbce->multi_counted_ruby_io_callbacks = 1;
  } else if (!rbce->has_ruby_io_callbacks && rbce->multi_counted_ruby_io_callbacks) {
    if (rbcm->ruby_io_callbacks > 0) {
      rbcm->ruby_io_callbacks--;
    }
    rbce->multi_counted_ruby_io_callbacks = 0;
  }
}

void rb_curl_multi_forget_easy(ruby_curl_multi *rbcm, void *rbce_ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)rbce_ptr;

  if (!rbcm || !rbce) {
    return;
  }

  if (rbce->multi_counted_ruby_io_callbacks) {
    if (rbcm->ruby_io_callbacks > 0) {
      rbcm->ruby_io_callbacks--;
    }
    rbce->multi_counted_ruby_io_callbacks = 0;
  }

  if (rbce->attached_multi == rbcm) {
    rbce->attached_multi = NULL;
  }

  if (!rbcm->attached) {
    return;
  }

  st_data_t key = (st_data_t)rbce;
  st_delete(rbcm->attached, &key, NULL);
}

CURLMcode rb_curl_multi_detach_easy(ruby_curl_multi *rbcm, void *rbce_ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)rbce_ptr;
  st_data_t key;

  if (!rbcm || !rbce || !rbcm->attached) {
    if (rbce && rbce->attached_multi == rbcm) {
      rbce->attached_multi = NULL;
      rbce->multi_counted_ruby_io_callbacks = 0;
    }
    return CURLM_OK;
  }

  key = (st_data_t)rbce;
  if (!st_lookup(rbcm->attached, key, NULL)) {
    if (rbce->attached_multi == rbcm) {
      rbce->attached_multi = NULL;
      rbce->multi_counted_ruby_io_callbacks = 0;
    }
    return CURLM_OK;
  }

  if (rbcm->handle && rbce->curl) {
    if (rb_curl_multi_same_process(rbcm)) {
      CURLMcode result = curl_multi_remove_handle(rbcm->handle, rbce->curl);
      if (result != CURLM_OK) {
        return result;
      }
    } else {
      rbce->inherited_multi_attached = 1;
    }
  }

  st_delete(rbcm->attached, &key, NULL);
  if (rbce->multi_counted_ruby_io_callbacks) {
    if (rbcm->ruby_io_callbacks > 0) {
      rbcm->ruby_io_callbacks--;
    }
    rbce->multi_counted_ruby_io_callbacks = 0;
  }
  if (rbce->attached_multi == rbcm) {
    rbce->attached_multi = NULL;
  }

  if (rbcm->active > 0) {
    rbcm->active--;
    if (rbcm->active == 0) {
      rbcm->running = 0;
    }
  }

  return CURLM_OK;
}

static void rb_curl_multi_detach_all(ruby_curl_multi *rbcm) {
  if (!rbcm || !rbcm->attached) {
    return;
  }

  st_table *attached = rbcm->attached;
  rbcm->attached = NULL;

  st_foreach(attached, detach_easy_entry, (st_data_t)rbcm);

  st_free_table(attached);

  rbcm->active = 0;
  rbcm->running = 0;
  rbcm->ruby_io_callbacks = 0;
}

static int rb_curl_multi_has_easy(ruby_curl_multi *rbcm, ruby_curl_easy *rbce) {
  st_data_t value = 0;

  if (!rbcm || !rbce || !rbcm->attached) {
    return 0;
  }

  return st_lookup(rbcm->attached, (st_data_t)rbce, &value);
}

/* Attachment, rather than easy.multi alone, distinguishes a live transfer
 * from a completed easy whose status callback still sees its former multi. */
int rb_curl_multi_easy_performing(void *rbce_ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)rbce_ptr;
  ruby_curl_multi *rbcm = ruby_curl_multi_pointer_if_compatible(rbce->multi);
  if (curb_multi_inherited_fast(rbcm)) {
    return 0;
  }
  return rbcm && rbcm->perform_active && rb_curl_multi_has_easy(rbcm, rbce);
}

static void ruby_curl_multi_check_thread(ruby_curl_multi *rbcm) {
  if (curb_multi_inherited_fast(rbcm)) {
    return;
  }
  if (rbcm->perform_active && rbcm->perform_thread != rb_thread_current()) {
    rb_raise(rb_eRuntimeError, "Cannot access a Curl::Multi handle performing on another thread");
  }
}

void rb_curl_multi_check_easy_thread(void *rbce_ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)rbce_ptr;
  ruby_curl_multi *rbcm = ruby_curl_multi_pointer_if_compatible(rbce->multi);
  if (rbcm && rb_curl_multi_has_easy(rbcm, rbce)) {
    ruby_curl_multi_check_thread(rbcm);
  }
}

void rb_curl_multi_remove_request_reference(VALUE self, VALUE easy) {
  VALUE requests;
  VALUE object_id;
  VALUE safety_signatures;

  if (NIL_P(self) || NIL_P(easy)) {
    return;
  }

  requests = rb_funcall(self, idRequests, 0);
  if (!RB_TYPE_P(requests, T_HASH)) {
    return;
  }

  object_id = rb_obj_id(easy);
  rb_hash_delete(requests, object_id);

  if (!rb_ivar_defined(self, id_native_safety_signatures_ivar)) {
    return;
  }

  safety_signatures = rb_ivar_get(self, id_native_safety_signatures_ivar);
  if (RB_TYPE_P(safety_signatures, T_HASH)) {
    rb_hash_delete(safety_signatures, object_id);
  }
}

/* TypedData-compatible free function */
static void curl_multi_free(void *ptr) {
  ruby_curl_multi *rbcm = (ruby_curl_multi *)ptr;
  if (!rbcm) {
    return;
  }

  rb_curl_multi_detach_all(rbcm);

  if (rbcm->socket_io_cache) {
    st_free_table(rbcm->socket_io_cache);
    rbcm->socket_io_cache = NULL;
  }
  rbcm->socket_poller_io = Qnil;

  if (rbcm->handle) {
    if (rb_curl_multi_same_process(rbcm)) {
      curl_multi_cleanup(rbcm->handle);
    } else {
#ifndef _WIN32
      curb_multi_close_tracked_sockets(rbcm);
#endif
      rb_curl_multi_abandon_inherited_ptr(rbcm->handle);
    }
    rbcm->handle = NULL;
  }
#ifndef _WIN32
  curb_multi_free_tracked_sockets(rbcm);
#endif

  xfree(rbcm);
}

static size_t curl_multi_memsize(const void *ptr) {
  const ruby_curl_multi *rbcm = (const ruby_curl_multi *)ptr;
  size_t size = sizeof(ruby_curl_multi);
#ifndef _WIN32
  /* The opensocket callback may resize this array without the GVL. */
  if (rbcm && !rbcm->perform_active) {
    size += rbcm->tracked_sockets_cap * sizeof(curb_tracked_socket);
  }
#else
  (void)rbcm;
#endif
  return size;
}

const rb_data_type_t ruby_curl_multi_data_type = {
  "Curl::Multi",
  {
    curl_multi_mark,
    curl_multi_free,
    curl_multi_memsize,
#ifdef RUBY_TYPED_FREE_IMMEDIATELY
#  ifdef HAVE_RB_GC_LOCATION
    curl_multi_compact,
#  else
    NULL, /* compact */
#  endif
#endif
  },
#ifdef RUBY_TYPED_FREE_IMMEDIATELY
  NULL, NULL, /* parent, data */
  RUBY_TYPED_FREE_IMMEDIATELY | CURB_TYPED_WB_PROTECTED
#endif
};

static void ruby_curl_multi_reapply_options(ruby_curl_multi *rbcm) {
  if (!rbcm || !rbcm->handle) {
    return;
  }
#ifdef HAVE_CURLMOPT_MAXCONNECTS
  if (rbcm->max_connects_set) {
    curl_multi_setopt(rbcm->handle, CURLMOPT_MAXCONNECTS, rbcm->max_connects);
  }
#endif
#ifdef HAVE_CURLMOPT_MAX_HOST_CONNECTIONS
  if (rbcm->max_host_connections_set) {
    curl_multi_setopt(rbcm->handle, CURLMOPT_MAX_HOST_CONNECTIONS, rbcm->max_host_connections);
  }
#endif
#ifdef HAVE_CURLMOPT_PIPELINING
  if (rbcm->pipeline_set) {
    curl_multi_setopt(rbcm->handle, CURLMOPT_PIPELINING, rbcm->pipeline);
  }
#endif
}

static void ruby_curl_multi_init(ruby_curl_multi *rbcm) {
  CURLM *new_handle;
  st_table *new_attached;

  /* Detach and clean up any prior handle before re-initializing. */
  if (rbcm->attached) {
    rb_curl_multi_detach_all(rbcm);
  }
  rbcm->active = 0;
  rbcm->running = 0;
  if (rbcm->handle) {
    if (rb_curl_multi_same_process(rbcm)) {
      curl_multi_cleanup(rbcm->handle);
    } else {
#ifndef _WIN32
      curb_multi_close_tracked_sockets(rbcm);
#endif
      rb_curl_multi_abandon_inherited_ptr(rbcm->handle);
    }
    rbcm->handle = NULL;
  }
#ifndef _WIN32
  rbcm->tracked_sockets_len = 0;
#endif

  new_handle = curl_multi_init();
  if (!new_handle) {
    rb_raise(mCurlErrFailedInit, "Failed to initialize multi handle");
  }

  new_attached = st_init_numtable();
  if (!new_attached) {
    curl_multi_cleanup(new_handle);
    rb_raise(rb_eNoMemError, "Failed to allocate multi attachment table");
  }

  rbcm->handle = new_handle;
  rbcm->attached = new_attached;
  rbcm->active = 0;
  rbcm->running = 0;
  rbcm->ruby_io_callbacks = 0;
  rbcm->closed = 0;
  rbcm->perform_active = 0;
  rbcm->perform_thread = Qnil;
  rbcm->callback_active = 0;
  rbcm->allow_close_during_perform = 0;
  rbcm->socket_poller_io = Qnil;
#ifndef _WIN32
  rbcm->fork_generation = curb_fork_generation;
  rbcm->owner_pid = getpid();
#endif
}

struct reattach_forked_easies_ctx {
  CURLM *new_handle;
  int reclone_failed;
  CURLMcode add_error;
};

static int mark_inherited_attached_i(st_data_t key, st_data_t val, st_data_t arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)key;
  (void)val;
  (void)arg;
  if (rbce) {
    rbce->inherited_multi_attached = 1;
  }
  return ST_CONTINUE;
}

static int reattach_forked_easy_i(st_data_t key, st_data_t val, st_data_t arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)key;
  struct reattach_forked_easies_ctx *ctx = (struct reattach_forked_easies_ctx *)arg;
  CURLMcode mcode;
  (void)val;

  if (!rbce || !rbce->curl) {
    return ST_CONTINUE;
  }
  if (!rb_curl_easy_reclone_for_child(rbce, NULL)) {
    ctx->reclone_failed = 1;
    return ST_STOP;
  }
  mcode = curl_multi_add_handle(ctx->new_handle, rbce->curl);
  if (mcode != CURLM_OK && mcode != CURLM_CALL_MULTI_PERFORM) {
    ctx->add_error = mcode;
    return ST_STOP;
  }
  return ST_CONTINUE;
}

static int rollback_reattached_easy_i(st_data_t key, st_data_t val, st_data_t arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)key;
  CURLM *new_handle = (CURLM *)arg;
  (void)val;
  if (rbce && rbce->curl && !rbce->inherited_multi_attached) {
    curl_multi_remove_handle(new_handle, rbce->curl);
  }
  return ST_CONTINUE;
}

static void ruby_curl_multi_reinit_after_fork(ruby_curl_multi *rbcm) {
  CURLM *old_handle = rbcm->handle;
  CURLM *new_handle;

  new_handle = curl_multi_init();
  if (!new_handle) {
    rb_raise(mCurlErrFailedInit, "Failed to initialize multi handle");
  }

  if (rbcm->attached && rbcm->attached->num_entries > 0) {
    struct reattach_forked_easies_ctx ctx = { new_handle, 0, CURLM_OK };
    st_foreach(rbcm->attached, mark_inherited_attached_i, (st_data_t)0);
    st_foreach(rbcm->attached, reattach_forked_easy_i, (st_data_t)&ctx);
    if (ctx.reclone_failed || ctx.add_error != CURLM_OK) {
      st_foreach(rbcm->attached, rollback_reattached_easy_i, (st_data_t)new_handle);
      curl_multi_cleanup(new_handle);
      if (ctx.reclone_failed) {
        rb_raise(eCurlErrFailedInit, "Failed to duplicate inherited Curl::Easy handles after fork");
      }
      raise_curl_multi_error_exception(ctx.add_error);
    }
  }

#ifndef _WIN32
  curb_multi_close_tracked_sockets(rbcm);
#endif
  rb_curl_multi_abandon_inherited_ptr(old_handle);

  if (rbcm->socket_io_cache) {
    st_free_table(rbcm->socket_io_cache);
    rbcm->socket_io_cache = NULL;
  }
  rbcm->socket_poller_io = Qnil;

  rbcm->handle = new_handle;
#ifndef _WIN32
  rbcm->fork_generation = curb_fork_generation;
  rbcm->owner_pid = getpid();
#endif
  if (!rbcm->attached) {
    rbcm->attached = st_init_numtable();
    if (!rbcm->attached) {
      curl_multi_cleanup(new_handle);
      rbcm->handle = NULL;
      rb_raise(rb_eNoMemError, "Failed to allocate multi attachment table");
    }
  }
  ruby_curl_multi_reapply_options(rbcm);
}

static void ruby_curl_multi_ensure_handle(VALUE self, ruby_curl_multi *rbcm) {
  (void)self;
  ruby_curl_multi_check_thread(rbcm);
  if (rbcm->handle && curb_multi_inherited_fast(rbcm)) {
    /* Inherited across fork(): never call curl_multi_cleanup() on the parent's
     * CURLM* (avoids Curl_thrdpool_destroy() deadlocks and TLS close_notify);
     * close tracked sockets directly, open a fresh multi for this child, and
     * reclone/reattach any easies that were already queued on it. */
    ruby_curl_multi_reinit_after_fork(rbcm);
    return;
  }
  if (!rbcm->handle) {
    if (rbcm->closed) {
      raise_curl_multi_error_exception(CURLM_BAD_HANDLE);
    }
    ruby_curl_multi_init(rbcm);
    ruby_curl_multi_reapply_options(rbcm);
  }
}

/*
 * call-seq:
 *   Curl::Multi.new                                   => #<Curl::Easy...>
 *
 * Create a new Curl::Multi instance
 */
static VALUE ruby_curl_multi_alloc(VALUE klass) {
  VALUE self;
  ruby_curl_multi *rbcm;

  self = TypedData_Make_Struct(klass, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  MEMZERO(rbcm, ruby_curl_multi, 1);
  rbcm->perform_thread = Qnil;
  rbcm->socket_poller_io = Qnil;

  return self;
}

static VALUE ruby_curl_multi_initialize(VALUE self) {
  ruby_curl_multi *rbcm;
  VALUE requests, signatures;

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);

  if (curb_multi_inherited_strict(rbcm)) {
    rbcm->perform_active = 0;
    rbcm->perform_thread = Qnil;
    rbcm->callback_active = 0;
    rbcm->allow_close_during_perform = 0;
  }

  if (rbcm->perform_active) {
    rb_raise(rb_eRuntimeError, "Cannot initialize an active Curl::Multi handle during perform");
  }

  requests = rb_ivar_get(self, id_requests_ivar);
  signatures = rb_ivar_get(self, id_native_safety_signatures_ivar);
  if (RB_TYPE_P(requests, T_HASH)) rb_hash_clear(requests);
  if (RB_TYPE_P(signatures, T_HASH)) rb_hash_clear(signatures);
  clear_multi_deferred_exception_if_any(self);
  clear_multi_deferred_exception_source_id_if_any(self);
  rbcm->max_connects_set = 0;
  rbcm->max_host_connections_set = 0;
  rbcm->pipeline_set = 0;
  ruby_curl_multi_init(rbcm);

  /*
   * The mark routine will be called by the garbage collector during its ``mark'' phase.
   * If your structure references other Ruby objects, then your mark function needs to
   * identify these objects using rb_gc_mark(value). If the structure doesn't reference
   * other Ruby objects, you can simply pass 0 as a function pointer.
   */
  return self;
}

/*
 * call-seq:
 *   Curl::Multi.default_timeout = 4 => 4
 *
 * Set the default timeout for Curl::Multi handles in the current Ractor. On
 * Rubies without Ractor this remains process-wide. This value is used when
 * libcurl cannot determine a timeout value when calling curl_multi_timeout.
 *
 */
VALUE ruby_curl_multi_set_default_timeout(VALUE klass, VALUE timeout) {
  long value = NUM2LONG(timeout);
  if (NIL_P(cRubyRactor)) {
    cCurlMutiDefaulttimeout = value;
  } else {
    curb_multi_set_ractor_setting(id_ractor_default_timeout_key, LONG2NUM(value));
  }
  return timeout;
}

/*
 * call-seq:
 *   Curl::Multi.default_timeout = 4 => 4
 *
 * Get the current Ractor's default timeout for Curl::Multi handles.
 *
 */
VALUE ruby_curl_multi_get_default_timeout(VALUE klass) {
  return LONG2NUM(curb_multi_default_timeout());
}

/*
 * call-seq:
 *   Curl::Multi.autoclose = true => true
 *
 * Automatically close open connections after each request in the current
 * Ractor. Otherwise, the connection will remain open for reuse until the next
 * GC.
 *
 */
VALUE ruby_curl_multi_set_autoclose(VALUE klass, VALUE onoff) {
  VALUE value = onoff == Qtrue ? Qtrue : Qfalse;
  if (NIL_P(cRubyRactor)) {
    cCurlMutiAutoClose = RTEST(value) ? 1 : 0;
  } else {
    curb_multi_set_ractor_setting(id_ractor_autoclose_key, value);
  }
  return onoff;
}

/*
 * call-seq:
 *   Curl::Multi.autoclose => true|false
 *
 * Get the current Ractor's default autoclose setting for Curl::Multi handles.
 *
 */
VALUE ruby_curl_multi_get_autoclose(VALUE klass) {
  return curb_multi_autoclose_enabled() ? Qtrue : Qfalse;
}

/*
 * call-seq:
 *   multi.requests                                   => [#<Curl::Easy...>, ...]
 * 
 * Returns an array containing all the active requests on this Curl::Multi object.
 */
/*
 * call-seq:
 * multi = Curl::Multi.new
 * multi.max_connects = 800
 *
 * Set the max connections in the cache for a multi handle
 */
static VALUE ruby_curl_multi_max_connects(VALUE self, VALUE count) {
#ifdef HAVE_CURLMOPT_MAXCONNECTS
  ruby_curl_multi *rbcm;
  long value = NUM2LONG(count);

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  ruby_curl_multi_ensure_handle(self, rbcm);

  curl_multi_setopt(rbcm->handle, CURLMOPT_MAXCONNECTS, value);
  rbcm->max_connects = value;
  rbcm->max_connects_set = 1;
#endif

  return count;
}

/*
 * call-seq:
 * multi = Curl::Multi.new
 * multi.max_host_connections = 1
 *
 * Set the max number of connections per host
 */
static VALUE ruby_curl_multi_max_host_connections(VALUE self, VALUE count) {
#ifdef HAVE_CURLMOPT_MAX_HOST_CONNECTIONS
  ruby_curl_multi *rbcm;
  long value = NUM2LONG(count);

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  ruby_curl_multi_ensure_handle(self, rbcm);

  curl_multi_setopt(rbcm->handle, CURLMOPT_MAX_HOST_CONNECTIONS, value);
  rbcm->max_host_connections = value;
  rbcm->max_host_connections_set = 1;
#endif

  return count;
}

/*
 * call-seq:
 * multi = Curl::Multi.new
 * multi.pipeline = true
 *
 * Pass a long set to 1 for HTTP/1.1 pipelining, 2 for HTTP/2 multiplexing, or 0 to disable.
 *  Enabling pipelining on a multi handle will make it attempt to perform HTTP Pipelining as 
 * far as possible for transfers using this handle. This means that if you add a second request 
 * that can use an already existing connection, the second request will be "piped" on the same
 * connection rather than being executed in parallel. (Added in 7.16.0, multiplex added in 7.43.0)
 *
 */
static VALUE ruby_curl_multi_pipeline(VALUE self, VALUE method) {
#ifdef HAVE_CURLMOPT_PIPELINING
  ruby_curl_multi *rbcm;

  long value;

  if (method == Qtrue) {
    value = 1;
  } else if (method == Qfalse) {
    value  = 0;
  } else {
    value = NUM2LONG(method);
  } 

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  ruby_curl_multi_ensure_handle(self, rbcm);
  curl_multi_setopt(rbcm->handle, CURLMOPT_PIPELINING, value);
  rbcm->pipeline = value;
  rbcm->pipeline_set = 1;
#endif
  return method;
}

/*
 * call-seq:
 * multi = Curl::Multi.new
 * easy = Curl::Easy.new('url')
 *
 * multi.add(easy)
 *
 * Add an easy handle to the multi stack
 */
VALUE ruby_curl_multi_add(VALUE self, VALUE easy) {
  CURLMcode mcode;
  ruby_curl_easy *rbce;
  ruby_curl_multi *rbcm;

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  rbce = ruby_curl_easy_get_handle(easy);
  ruby_curl_multi_ensure_handle(self, rbcm);

  if (rbce->setup_active) {
    rb_raise(rb_eRuntimeError, "Cannot add a Curl::Easy handle while it is being set up");
  }

  if (rb_curl_multi_has_easy(rbcm, rbce)) {
    return self;
  }

  if (rbce->attached_multi && rbce->attached_multi != rbcm) {
    rb_raise(rb_eRuntimeError, "Cannot add an active Curl::Easy handle to another Curl::Multi");
  }

  if (!rbcm->attached) {
    rbcm->attached = st_init_numtable();
    if (!rbcm->attached) {
      rb_raise(rb_eNoMemError, "Failed to allocate multi attachment table");
    }
  }

  /* setup the easy handle (may invoke Ruby coercions/iterators) */
  ruby_curl_easy_setup(rbce);

  /* Re-verify state in case Ruby code in setup closed multi or re-entered add. */
  if (!rbcm->handle || rbcm->closed) {
    if (!rbce->attached_multi) {
      ruby_curl_easy_cleanup(easy, rbce);
    }
    raise_curl_multi_error_exception(CURLM_BAD_HANDLE);
  }
  if (rb_curl_multi_has_easy(rbcm, rbce)) {
    return self;
  }
  if (rbce->attached_multi && rbce->attached_multi != rbcm) {
    rb_raise(rb_eRuntimeError, "Cannot add an active Curl::Easy handle to another Curl::Multi");
  }

  mcode = curl_multi_add_handle(rbcm->handle, rbce->curl);
  if (mcode != CURLM_CALL_MULTI_PERFORM && mcode != CURLM_OK) {
    /* Only tear down easy resources if easy wasn't already added elsewhere. */
    if (!rbce->attached_multi
#ifdef HAVE_CURLM_ADDED_ALREADY
        && mcode != CURLM_ADDED_ALREADY
#endif
    ) {
      ruby_curl_easy_cleanup(easy, rbce);
    }

    raise_curl_multi_error_exception(mcode);
  }

  rbce->multi_attachment_generation = ++rbcm->attachment_sequence;
  st_insert(rbcm->attached, (st_data_t)rbce, (st_data_t)easy);
  CURB_OBJ_WRITTEN(self, Qundef, easy);
  rbce->attached_multi = rbcm;
  rb_curl_multi_sync_easy_callbacks(rbcm, rbce);
  rbcm->active++;

  /* Increase the running count, so that the perform loop keeps running.
   * If this number is not correct, the next call to curl_multi_perform will correct it. */
  rbcm->running++;

  /* track a reference to associated multi handle */
  CURB_OBJ_WRITE(easy, &rbce->multi, self);

  return self;
}

/*
 * call-seq:
 * multi = Curl::Multi.new
 * easy = Curl::Easy.new('url')
 *
 * multi.add(easy)
 *
 * # sometime later
 * multi.remove(easy)
 *
 * Remove an easy handle from a multi stack.
 *
 * Will raise an exception if the easy handle is not found
 */
VALUE ruby_curl_multi_remove(VALUE self, VALUE rb_easy_handle) {
  ruby_curl_multi *rbcm;

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);

  ruby_curl_multi_check_thread(rbcm);
  rb_curl_multi_remove(rbcm, rb_easy_handle);

  return self;
}

static void rb_curl_multi_remove(ruby_curl_multi *rbcm, VALUE easy) {
  CURLMcode result;
  ruby_curl_easy *rbce;

  if (!rbcm->handle) {
    raise_curl_multi_error_exception(CURLM_BAD_HANDLE);
  }

  rbce = ruby_curl_easy_get_handle(easy);
  if (!rb_curl_multi_has_easy(rbcm, rbce)) {
    return;
  }

  if (curb_multi_inherited_strict(rbcm)) {
    /* Inherited across fork(): close tracked sockets, abandon parent's CURLM*,
     * and reclone attached easies onto a fresh child CURLM* before removing. */
    ruby_curl_multi_reinit_after_fork(rbcm);
  }
  result = curl_multi_remove_handle(rbcm->handle, rbce->curl);
  if (result != 0) {
    raise_curl_multi_error_exception(result);
  }

  if (rbcm->active > 0) {
    rbcm->active--;
    if (rbcm->active == 0) {
      rbcm->running = 0;
    }
  }

  rb_curl_multi_forget_easy(rbcm, rbce);
  rbce->multi = Qnil;
  ruby_curl_easy_cleanup(easy, rbce);
}

struct status_handler_call_args {
  VALUE proc;
  VALUE arg1;
  VALUE arg2;
};

// on_success, on_failure, on_complete
static VALUE call_status_handler1(VALUE argp) {
  struct status_handler_call_args *args = (struct status_handler_call_args *)argp;
  return rb_funcall(args->proc, idCall, 1, args->arg1);
}
static VALUE call_status_handler2(VALUE argp) {
  struct status_handler_call_args *args = (struct status_handler_call_args *)argp;
  return rb_funcall(args->proc, idCall, 2, args->arg1, args->arg2);
}

/* Finalize native C response buffers (materialize any OOM/limit error,
 * trim excess capacity on unknown-length responses). */
static void finalize_default_buffers(ruby_curl_easy *rbce) {
  rb_curl_easy_finalize_native_buffers(rbce);
}

static void flush_stderr_if_any(ruby_curl_easy *rbce) {
  VALUE stderr_io;
  if (!rbce->stderr_file && NIL_P(rbce->opts)) {
    return;
  }
  stderr_io = rb_hash_aref(rbce->opts, sym_stderr_io);
  /* The caller may have closed their IO; curb's own stream stays valid. */
  if (!NIL_P(stderr_io) && !RTEST(rb_funcall(stderr_io, idClosedP, 0))) {
    rb_funcall(stderr_io, idFlush, 0);
  }
  if (rbce->stderr_file) {
    fflush(rbce->stderr_file);
  }
}

/* Helper to locate the Ruby Easy VALUE from the attached table using the
 * underlying CURL* handle when CURLINFO_PRIVATE is unavailable or stale. */
struct find_easy_ctx { CURL *handle; VALUE easy; };
static int find_easy_by_handle_i(st_data_t key, st_data_t val, st_data_t arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)key;
  struct find_easy_ctx *ctx = (struct find_easy_ctx *)arg;
  if (rbce && rbce->curl == ctx->handle) {
    ctx->easy = (VALUE)val;
    return ST_STOP;
  }
  return ST_CONTINUE;
}

static VALUE find_easy_by_handle(ruby_curl_multi *rbcm, CURL *easy_handle) {
  if (!rbcm || !rbcm->attached) return Qnil;
  struct find_easy_ctx ctx; ctx.handle = easy_handle; ctx.easy = Qnil;
  st_foreach(rbcm->attached, find_easy_by_handle_i, (st_data_t)&ctx);
  return ctx.easy;
}

static VALUE find_easy_value_for_handle(ruby_curl_multi *rbcm, CURL *easy_handle) {
  VALUE easy = Qnil;
  ruby_curl_easy *rbce = NULL;

  CURLcode private_rc = curl_easy_getinfo(easy_handle, CURLINFO_PRIVATE, (char **)&rbce);
  if (private_rc == CURLE_OK && rbce) {
    easy = rbce->self;
  }

  if (NIL_P(easy) || !RB_TYPE_P(easy, T_DATA)) {
    easy = find_easy_by_handle(rbcm, easy_handle);
  }

  return easy;
}

struct multi_complete_callback_args {
  VALUE self;
  VALUE easy;
  ruby_curl_multi *rbcm;
  ruby_curl_easy *rbce;
  int result;
  /* rbcm->attachment_sequence before the callbacks ran; easies stamped later
   * were attached (or re-attached) by the callbacks. */
  unsigned long attachment_sequence_before;
};

struct collect_new_attached_easies_ctx {
  unsigned long attachment_sequence_before;
  VALUE easies;
};

static int collect_new_attached_easies_i(st_data_t key, st_data_t val, st_data_t arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)key;
  struct collect_new_attached_easies_ctx *ctx = (struct collect_new_attached_easies_ctx *)arg;

  if (!rbce) {
    return ST_CONTINUE;
  }

  if (rbce->multi_attachment_generation > ctx->attachment_sequence_before) {
    rb_ary_push(ctx->easies, (VALUE)val);
  }

  return ST_CONTINUE;
}

/* Only runs when a completion callback raised, so this walk over the
 * attached table stays off the per-completion path. */
static void rb_curl_multi_remove_easies_attached_since(VALUE self, ruby_curl_multi *rbcm, unsigned long attachment_sequence_before) {
  struct collect_new_attached_easies_ctx ctx;
  VALUE easies = rb_ary_new();
  long index;

  if (!rbcm || !rbcm->attached) {
    return;
  }

  ctx.attachment_sequence_before = attachment_sequence_before;
  ctx.easies = easies;
  st_foreach(rbcm->attached, collect_new_attached_easies_i, (st_data_t)&ctx);

  for (index = 0; index < RARRAY_LEN(easies); index++) {
    VALUE easy = rb_ary_entry(easies, index);
    ruby_curl_easy *rbce = NULL;

    if (NIL_P(easy) || !RB_TYPE_P(easy, T_DATA)) {
      continue;
    }

    TypedData_Get_Struct(easy, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
    if (!rbce || rbce->multi != self || !rb_curl_multi_has_easy(rbcm, rbce)) {
      continue;
    }

    rb_curl_multi_remove_request_reference(self, easy);
    rb_curl_multi_remove(rbcm, easy);
  }

  RB_GC_GUARD(easies);
}

static void stash_and_raise_status_callback_error_if_unmasked(struct multi_complete_callback_args *args, VALUE *raised_slot, VALUE easy_callback_error) {
  VALUE exception;

  if (!NIL_P(easy_callback_error)) {
    return;
  }

  exception = take_status_callback_exception_if_any(raised_slot);
  if (NIL_P(exception)) {
    return;
  }

  stash_multi_exception_if_unset(args->self, exception, args->easy);
  rb_curl_multi_remove_easies_attached_since(args->self, args->rbcm, args->attachment_sequence_before);
  rb_exc_raise(exception);
}

static VALUE rb_curl_multi_run_completion_callbacks(VALUE argp) {
  struct multi_complete_callback_args *args = (struct multi_complete_callback_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  long response_code = -1;
  VALUE easy_callback_error = Qnil;
  VALUE raised_exc = Qnil;
  VALUE proc;
  struct status_handler_call_args callargs;
  long redirect_count = 0;
  CURLcode info_result;

  args->rbcm->callback_active = 1;

  easy_callback_error = take_easy_callback_error_if_any(args->easy);
  if (!NIL_P(easy_callback_error)) {
    stash_multi_exception_if_unset(args->self, easy_callback_error, args->easy);
  }

  proc = rb_hash_aref(rbce->opts, sym_complete_proc);
  if (!NIL_P(proc)) {
    callargs.proc = proc;
    callargs.arg1 = args->easy;
    callargs.arg2 = Qnil;
    args->rbce->callback_active = 1;
    rb_rescue(call_status_handler1, (VALUE)&callargs, callback_exception, (VALUE)&raised_exc);
    args->rbce->callback_active = 0;
    stash_and_raise_status_callback_error_if_unmasked(args, &raised_exc, easy_callback_error);
  }

#ifdef HAVE_CURLINFO_RESPONSE_CODE
  info_result = curl_easy_getinfo(args->rbce->curl, CURLINFO_RESPONSE_CODE, &response_code);
#else /* use fdsets path for waiting */
  // old libcurl
  info_result = curl_easy_getinfo(args->rbce->curl, CURLINFO_HTTP_CODE, &response_code);
#endif
  if (info_result != CURLE_OK) {
    raise_curl_easy_error_exception(info_result);
  }
  info_result = curl_easy_getinfo(args->rbce->curl, CURLINFO_REDIRECT_COUNT, &redirect_count);
  if (info_result != CURLE_OK) {
    raise_curl_easy_error_exception(info_result);
  }

  if (args->result != 0) {
    proc = rb_hash_aref(rbce->opts, sym_failure_proc);
    if (!NIL_P(proc)) {
      callargs.proc = proc;
      callargs.arg1 = args->easy;
      callargs.arg2 = rb_curl_easy_error(args->result);
      args->rbce->callback_active = 1;
      rb_rescue(call_status_handler2, (VALUE)&callargs, callback_exception, (VALUE)&raised_exc);
      args->rbce->callback_active = 0;
      stash_and_raise_status_callback_error_if_unmasked(args, &raised_exc, easy_callback_error);
    }
  } else if (((response_code >= 200 && response_code < 300) || response_code == 0) &&
             !NIL_P(proc = rb_hash_aref(rbce->opts, sym_success_proc))) {
    /* Non-HTTP transfers such as file reads can succeed with a zero status. */
    callargs.proc = proc;
    callargs.arg1 = args->easy;
    callargs.arg2 = Qnil;
    args->rbce->callback_active = 1;
    rb_rescue(call_status_handler1, (VALUE)&callargs, callback_exception, (VALUE)&raised_exc);
    args->rbce->callback_active = 0;
    stash_and_raise_status_callback_error_if_unmasked(args, &raised_exc, easy_callback_error);
  } else if (((response_code >= 300 && response_code < 400) || redirect_count > 0) &&
             !NIL_P(proc = rb_hash_aref(rbce->opts, sym_redirect_proc))) {
    if (rbce->follow_location || rbce->max_redirs != 0) {
      callargs.proc = proc;
      callargs.arg1 = args->easy;
      callargs.arg2 = rb_curl_easy_error(args->result);
      args->rbce->callback_active = 1;
      rb_rescue(call_status_handler2, (VALUE)&callargs, callback_exception, (VALUE)&raised_exc);
      args->rbce->callback_active = 0;
      stash_and_raise_status_callback_error_if_unmasked(args, &raised_exc, easy_callback_error);
    }
  } else if (response_code >= 400 && response_code < 500) {
    proc = rb_hash_aref(rbce->opts, sym_missing_proc);
    if (!NIL_P(proc)) {
      callargs.proc = proc;
      callargs.arg1 = args->easy;
      callargs.arg2 = rb_curl_easy_error(args->result);
      args->rbce->callback_active = 1;
      rb_rescue(call_status_handler2, (VALUE)&callargs, callback_exception, (VALUE)&raised_exc);
      args->rbce->callback_active = 0;
      stash_and_raise_status_callback_error_if_unmasked(args, &raised_exc, easy_callback_error);
    }
  } else if (response_code >= 500 && response_code <= 999) {
    proc = rb_hash_aref(rbce->opts, sym_failure_proc);
    if (!NIL_P(proc)) {
      callargs.proc = proc;
      callargs.arg1 = args->easy;
      callargs.arg2 = rb_curl_easy_error(args->result);
      args->rbce->callback_active = 1;
      rb_rescue(call_status_handler2, (VALUE)&callargs, callback_exception, (VALUE)&raised_exc);
      args->rbce->callback_active = 0;
      stash_and_raise_status_callback_error_if_unmasked(args, &raised_exc, easy_callback_error);
    }
  }

  raise_completion_callback_error_if_any(&raised_exc, easy_callback_error);
  return Qnil;
}

static VALUE rb_curl_multi_finish_completion_callbacks(VALUE argp) {
  struct multi_complete_callback_args *args = (struct multi_complete_callback_args *)argp;

  if (!args->rbce) {
    return Qnil;
  }

  if (args->rbce->callback_active) {
    args->rbce->callback_active = 0;
  }

  if (args->rbcm) {
    args->rbcm->callback_active = 0;
  }

  if (args->rbce->multi == args->self && !rb_curl_multi_has_easy(args->rbcm, args->rbce)) {
    args->rbce->multi = Qnil;
  }

  return Qnil;
}

static void rb_curl_mutli_handle_complete(VALUE self, CURL *easy_handle, int result) {
  VALUE easy = Qnil;
  ruby_curl_easy *rbce = NULL;
  ruby_curl_multi *rbcm = NULL;
  CURLMcode mcode;

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);

  easy = find_easy_value_for_handle(rbcm, easy_handle);
  if (!NIL_P(easy) && RB_TYPE_P(easy, T_DATA)) {
    TypedData_Get_Struct(easy, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  }

  /* If we still cannot identify the easy handle, remove it and bail. */
  if (NIL_P(easy) || !RB_TYPE_P(easy, T_DATA) || !rbce) {
    if (rbcm && rbcm->handle && easy_handle) {
      curl_multi_remove_handle(rbcm->handle, easy_handle);
    }
    return;
  }

  rbce->last_result = result; /* save the last easy result code */

  /* Flush C-level stderr buffer before removing the handle from libcurl. */
  if (rbce->stderr_file) {
    fflush(rbce->stderr_file);
  }

  /* Detach the easy from libcurl and the Ruby requests table before running
   * status callbacks, but preserve easy.multi until the callbacks finish. */
  mcode = curl_multi_remove_handle(rbcm->handle, rbce->curl);
  if (mcode != CURLM_OK) {
    raise_curl_multi_error_exception(mcode);
  }

  if (rbcm->active > 0) {
    rbcm->active--;
  }

  rb_curl_multi_remove_request_reference(self, easy);
  rb_curl_multi_forget_easy(rbcm, rbce);
  ruby_curl_easy_cleanup(easy, rbce);

  /* after running a request cleanup the headers, these are set before each request */
  if (rbce->curl_headers) {
    curl_slist_free_all(rbce->curl_headers);
    rbce->curl_headers = NULL;
  }

  /* Flush caller stderr_io and native stderr_file once after removal. */
  flush_stderr_if_any(rbce);
  finalize_default_buffers(rbce);

  struct multi_complete_callback_args args = {
    self,
    easy,
    rbcm,
    rbce,
    result,
    rbcm->attachment_sequence
  };
  rb_ensure(rb_curl_multi_run_completion_callbacks, (VALUE)&args,
            rb_curl_multi_finish_completion_callbacks, (VALUE)&args);
  RB_GC_GUARD(easy);
}

static void rb_curl_multi_read_info(VALUE self, CURLM *multi_handle) {
  int msgs_left;

  CURLcode c_easy_result;
  CURLMsg *c_multi_result; // for picking up messages with the transfer status
  CURL *c_easy_handle;
  ruby_curl_multi *rbcm = NULL;

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);

  /* Check for finished easy handles and remove from the multi handle.
   * curl_multi_info_read will query for messages from individual handles.
   *
   * The messages fetched with this function are removed from the curl internal
   * queue and when there are no messages left it will return NULL (and break
   * the loop effectively).
   */
  int jump_state = 0;

  while ((c_multi_result = curl_multi_info_read(multi_handle, &msgs_left))) {
    // A message is there, but we really care only about transfer completetion.
    if (c_multi_result->msg != CURLMSG_DONE) continue;

    c_easy_handle = c_multi_result->easy_handle;
    c_easy_result = c_multi_result->data.result; /* return code for transfer */

    struct multi_handle_complete_args args = { self, c_easy_handle, c_easy_result };
    int state = 0;
    rb_protect(rb_curl_mutli_handle_complete_protected, (VALUE)&args, &state);
    if (state) {
      VALUE err = rb_errinfo();
      if (!NIL_P(err) && !SPECIAL_CONST_P(err) && BUILTIN_TYPE(err) == T_OBJECT &&
          rb_obj_is_kind_of(err, rb_eException)) {
        stash_multi_exception_if_unset(self, err, find_easy_value_for_handle(rbcm, c_easy_handle));
        rb_set_errinfo(Qnil);
      } else {
        /* Non-exception jump tag (throw/break/return): rb_errinfo() holds an
         * internal T_IMEMO; never stash it in @__curb_deferred_exception. */
        jump_state = state;
        break;
      }
    }
  }

  if (jump_state) {
    rb_jump_tag(jump_state);
  }

  raise_multi_deferred_exception_if_idle(self);
}

#ifdef HAVE_RB_THREAD_CALL_WITHOUT_GVL
struct multi_perform_gvl_args {
  CURLM *handle;
  int *still_running;
  CURLMcode mcode;
};

static void *curb_multi_perform_without_gvl(void *p) {
  struct multi_perform_gvl_args *args = (struct multi_perform_gvl_args *)p;
  args->mcode = curl_multi_perform(args->handle, args->still_running);
  return NULL;
}
#endif

/* called within ruby_curl_multi_perform */
static void rb_curl_multi_run(VALUE self, ruby_curl_multi *rbcm, int *still_running) {
  CURLMcode mcode;

  /*
   * Perform all pending actions on every easy handle attached to this multi
   * handle. When no attached easy has Ruby I/O callbacks armed, all active
   * libcurl callbacks (native C default body/header buffers, opensocket,
   * prereq) are pure C and never touch the Ruby VM, so we can release the GVL
   * for TLS handshakes, crypto, HTTP/2 framing, decompression, and socket I/O.
   */
#ifdef HAVE_RB_THREAD_CALL_WITHOUT_GVL
  if (rbcm->ruby_io_callbacks == 0) {
    struct multi_perform_gvl_args args = { rbcm->handle, still_running, CURLM_OK };
    rb_thread_call_without_gvl(curb_multi_perform_without_gvl, &args, RUBY_UBF_IO, NULL);
    mcode = args.mcode;
  } else {
    mcode = curl_multi_perform(rbcm->handle, still_running);
  }
#else
  mcode = curl_multi_perform(rbcm->handle, still_running);
#endif

  if (mcode != CURLM_OK && mcode != CURLM_CALL_MULTI_PERFORM) {
    raise_curl_multi_error_exception(mcode);
  }

  /*
   * Everything is ok, but this does not mean all the transfers are completed.
   * There is no data to read or write available for Curl at the moment.
   *
   * At this point we can return control to the caller to do something else while
   * curl is waiting for more actions to queue.
   */
}

#if defined(HAVE_CURL_MULTI_SOCKET_ACTION) && defined(HAVE_CURLMOPT_SOCKETFUNCTION) && defined(HAVE_CURLMOPT_TIMERFUNCTION) && defined(HAVE_RB_THREAD_FD_SELECT) && !defined(_WIN32)
/* ---- socket-action implementation (scheduler-friendly) ---- */

/*
 * Under a fiber scheduler, mirror libcurl's socket interest into a kernel
 * event queue (epoll or kqueue) and wait on that single descriptor with the
 * scheduler's io_wait hook. Every scheduler implements io_wait, so this avoids
 * the optional io_select hook (which Async implements by starting a thread
 * per call) and the one-descriptor fallback for schedulers without it.
 */
#if defined(HAVE_SYS_EPOLL_H) && defined(HAVE_EPOLL_CREATE1)
#include <sys/epoll.h>
#define CURB_SOCKET_POLLER 1
#define CURB_SOCKET_POLLER_EPOLL 1
#define CURB_SOCKET_POLLER_NAME "epoll"
#elif defined(HAVE_SYS_EVENT_H) && defined(HAVE_KQUEUE)
#include <sys/types.h>
#include <sys/event.h>
#define CURB_SOCKET_POLLER 1
#define CURB_SOCKET_POLLER_KQUEUE 1
#define CURB_SOCKET_POLLER_NAME "kqueue"
#endif

/* Events harvested per poller read; more are collected on following rounds. */
#define CURB_SOCKET_POLLER_BATCH 64

typedef struct {
  VALUE multi;            /* owning Curl::Multi Ruby object for write barriers */
  ruby_curl_multi *rbcm;  /* owns socket_io_cache and socket_poller_io for GC marking */
  st_table *sock_map;     /* key: int fd, value: int 'what' (CURL_POLL_*) */
  long long timeout_deadline_ms; /* absolute deadline for CURL_SOCKET_TIMEOUT */
  int poller_fd;          /* epoll/kqueue descriptor, or -1 when unused */
} multi_socket_ctx;

static long long multi_socket_current_time_ms(void) {
#if defined(CLOCK_MONOTONIC)
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
    return ((long long)ts.tv_sec * 1000) + (ts.tv_nsec / 1000000);
  }
#endif

  struct timeval tv;
  gettimeofday(&tv, NULL);
  return ((long long)tv.tv_sec * 1000) + (tv.tv_usec / 1000);
}

static int multi_socket_timer_due(multi_socket_ctx *ctx) {
  return ctx && ctx->timeout_deadline_ms >= 0 &&
    multi_socket_current_time_ms() >= ctx->timeout_deadline_ms;
}

#if CURB_SOCKET_DEBUG
static void curb_debugf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  fflush(stderr);
  va_end(ap);
}

static const char *poll_what_str(int what, char *buf, size_t n) {
  /* what is one of CURL_POLL_*, not a bitmask except INOUT */
  if (what == CURL_POLL_REMOVE) snprintf(buf, n, "REMOVE");
  else if (what == CURL_POLL_IN) snprintf(buf, n, "IN");
  else if (what == CURL_POLL_OUT) snprintf(buf, n, "OUT");
  else if (what == CURL_POLL_INOUT) snprintf(buf, n, "INOUT");
  else snprintf(buf, n, "WHAT=%d", what);
  return buf;
}

static const char *cselect_flags_str(int flags, char *buf, size_t n) {
  char tmp[32]; tmp[0] = 0;
  int off = 0;
  if (flags & CURL_CSELECT_IN)  off += snprintf(tmp+off, (size_t)(sizeof(tmp)-off), "%sIN",  off?"|":"");
  if (flags & CURL_CSELECT_OUT) off += snprintf(tmp+off, (size_t)(sizeof(tmp)-off), "%sOUT", off?"|":"");
  if (flags & CURL_CSELECT_ERR) off += snprintf(tmp+off, (size_t)(sizeof(tmp)-off), "%sERR", off?"|":"");
  if (off == 0) snprintf(tmp, sizeof(tmp), "0");
  snprintf(buf, n, "%s", tmp);
  return buf;
}
#else
#define poll_what_str(...) ""
#define cselect_flags_str(...) ""
#endif

#if defined(RB_INTEGER_TYPE_P)
#define CURB_INTEGER_P(value) RB_INTEGER_TYPE_P(value)
#else
#define CURB_INTEGER_P(value) (FIXNUM_P(value) || RB_TYPE_P((value), T_BIGNUM))
#endif

static int multi_socket_wait_events_for_curl_poll(int what) {
  if (what == CURL_POLL_IN) return RB_WAITFD_IN;
  if (what == CURL_POLL_OUT) return RB_WAITFD_OUT;
  if (what == CURL_POLL_INOUT) return RB_WAITFD_IN | RB_WAITFD_OUT;
  return RB_WAITFD_IN | RB_WAITFD_OUT;
}

static int multi_socket_cselect_flags_for_curl_poll(int what) {
  int flags = 0;

  if (what == CURL_POLL_IN || what == CURL_POLL_INOUT) flags |= CURL_CSELECT_IN;
  if (what == CURL_POLL_OUT || what == CURL_POLL_INOUT) flags |= CURL_CSELECT_OUT;
  if (flags == 0) flags = CURL_CSELECT_IN | CURL_CSELECT_OUT;

  return flags;
}

static int multi_socket_cselect_flags_for_wait_events(int events) {
  int flags = 0;

  if (events & RB_WAITFD_IN) flags |= CURL_CSELECT_IN;
  if (events & RB_WAITFD_OUT) flags |= CURL_CSELECT_OUT;
#ifdef RB_WAITFD_PRI
  if (events & RB_WAITFD_PRI) flags |= CURL_CSELECT_ERR;
#endif

  return flags;
}

#ifdef CURB_SOCKET_POLLER
static int multi_socket_poller_create(void) {
#if defined(CURB_SOCKET_POLLER_EPOLL)
  return epoll_create1(EPOLL_CLOEXEC);
#else
  int fd = kqueue();
  if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
  return fd;
#endif
}

/*
 * Bring the poller's interest for fd from old_what to new_what, where each is
 * a CURL_POLL_IN/OUT/INOUT mask and 0 means "not registered". Registration is
 * level-triggered so readiness left unconsumed is reported again. Errors are
 * ignored: the kernel drops closed descriptors from both epoll and kqueue on
 * its own, so a stale delete or a re-add after fd reuse is harmless.
 */
static void multi_socket_poller_update(multi_socket_ctx *ctx, int fd, int old_what, int new_what) {
  if (!ctx || ctx->poller_fd < 0 || old_what == new_what) return;
#if defined(CURB_SOCKET_POLLER_EPOLL)
  {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.data.fd = fd;
    if (new_what & CURL_POLL_IN) ev.events |= EPOLLIN;
    if (new_what & CURL_POLL_OUT) ev.events |= EPOLLOUT;

    if (new_what == 0) {
      epoll_ctl(ctx->poller_fd, EPOLL_CTL_DEL, fd, &ev);
    } else if (old_what == 0) {
      if (epoll_ctl(ctx->poller_fd, EPOLL_CTL_ADD, fd, &ev) != 0 && errno == EEXIST) {
        epoll_ctl(ctx->poller_fd, EPOLL_CTL_MOD, fd, &ev);
      }
    } else if (epoll_ctl(ctx->poller_fd, EPOLL_CTL_MOD, fd, &ev) != 0 && errno == ENOENT) {
      epoll_ctl(ctx->poller_fd, EPOLL_CTL_ADD, fd, &ev);
    }
  }
#else
  {
    /* kqueue tracks read and write as separate filters. Apply each change on
     * its own so one failing change cannot skip the others. */
    struct kevent change;
    int old_read = (old_what & CURL_POLL_IN) != 0;
    int new_read = (new_what & CURL_POLL_IN) != 0;
    int old_write = (old_what & CURL_POLL_OUT) != 0;
    int new_write = (new_what & CURL_POLL_OUT) != 0;

    if (old_read != new_read) {
      EV_SET(&change, fd, EVFILT_READ, new_read ? EV_ADD : EV_DELETE, 0, 0, NULL);
      kevent(ctx->poller_fd, &change, 1, NULL, 0, NULL);
    }
    if (old_write != new_write) {
      EV_SET(&change, fd, EVFILT_WRITE, new_write ? EV_ADD : EV_DELETE, 0, 0, NULL);
      kevent(ctx->poller_fd, &change, 1, NULL, 0, NULL);
    }
  }
#endif
}
#endif

static void multi_socket_forget_fd(multi_socket_ctx *ctx, int fd) {
  st_data_t key = (st_data_t)fd;
  st_data_t rec;

  if (!ctx) return;
  if (ctx->sock_map && st_delete(ctx->sock_map, &key, &rec)) {
#ifdef CURB_SOCKET_POLLER
    multi_socket_poller_update(ctx, fd, (int)rec, 0);
#endif
  }
  if (ctx->rbcm && ctx->rbcm->socket_io_cache) {
    key = (st_data_t)fd;
    st_delete(ctx->rbcm->socket_io_cache, &key, NULL);
  }
}

static int multi_socket_fd_valid_p(int fd) {
  if (fd < 0) return 0;

  errno = 0;
  return fcntl(fd, F_GETFD) != -1 || errno != EBADF;
}

static int multi_socket_cb(CURL *easy, curl_socket_t s, int what, void *userp, void *socketp) {
  multi_socket_ctx *ctx = (multi_socket_ctx *)userp;
  (void)easy; (void)socketp;
  int fd = (int)s;

  if (!ctx || !ctx->sock_map) return 0;
  if (fd < 0) return 0;

  if (what == CURL_POLL_REMOVE) {
    multi_socket_forget_fd(ctx, fd);
#if CURB_SOCKET_DEBUG
    {
      char b[16];
      curb_debugf("[curb.socket] sock_cb fd=%d what=%s (removed)", fd, poll_what_str(what, b, sizeof(b)));
    }
#endif
  } else {
    /* store current interest mask for this fd */
    st_data_t key = (st_data_t)fd;
    st_data_t old_what = 0;
    int tracked = st_lookup(ctx->sock_map, key, &old_what);
#ifdef CURB_SOCKET_POLLER
    multi_socket_poller_update(ctx, fd, tracked ? (int)old_what : 0, what);
#endif
    st_insert(ctx->sock_map, (st_data_t)fd, (st_data_t)what);
#if CURB_SOCKET_DEBUG
    {
      char b[16];
      curb_debugf("[curb.socket] sock_cb fd=%d what=%s (tracked)", fd, poll_what_str(what, b, sizeof(b)));
    }
#endif
  }
  return 0;
}

static int multi_timer_cb(CURLM *multi, long timeout_ms, void *userp) {
  (void)multi;
  multi_socket_ctx *ctx = (multi_socket_ctx *)userp;
  if (ctx) {
    ctx->timeout_deadline_ms = timeout_ms < 0 ? -1 : multi_socket_current_time_ms() + timeout_ms;
  }
  curb_debugf("[curb.socket] timer_cb timeout_ms=%ld", timeout_ms);
  return 0;
}

struct build_fdset_args { rb_fdset_t *r; rb_fdset_t *w; rb_fdset_t *e; int maxfd; };
static int rb_fdset_from_sockmap_i(st_data_t key, st_data_t val, st_data_t argp) {
  struct build_fdset_args *a = (struct build_fdset_args *)argp;
  int fd = (int)key;
  int what = (int)val;
  if (what & CURL_POLL_IN) rb_fd_set(fd, a->r);
  if (what & CURL_POLL_OUT) rb_fd_set(fd, a->w);
  rb_fd_set(fd, a->e);
  if (fd > a->maxfd) a->maxfd = fd;
  return ST_CONTINUE;
}
CURB_MAYBE_UNUSED_DECL
static void rb_fdset_from_sockmap(st_table *map, rb_fdset_t *rfds, rb_fdset_t *wfds, rb_fdset_t *efds, int *maxfd_out) {
  if (!map) { *maxfd_out = -1; return; }
  struct build_fdset_args a; a.r = rfds; a.w = wfds; a.e = efds; a.maxfd = -1;
  st_foreach(map, rb_fdset_from_sockmap_i, (st_data_t)&a);
  *maxfd_out = a.maxfd;
}

struct ready_fd {
  int fd;
  int flags;
};

struct collect_ready_fd_args {
  rb_fdset_t *r;
  rb_fdset_t *w;
  rb_fdset_t *e;
  struct ready_fd *fds;
  int capacity;
  int count;
};

static int collect_ready_fd_i(st_data_t key, st_data_t val, st_data_t argp) {
  (void)val;
  struct collect_ready_fd_args *a = (struct collect_ready_fd_args *)argp;
  int fd = (int)key;
  int flags = 0;
  if (rb_fd_isset(fd, a->r)) flags |= CURL_CSELECT_IN;
  if (rb_fd_isset(fd, a->w)) flags |= CURL_CSELECT_OUT;
  if (rb_fd_isset(fd, a->e)) flags |= CURL_CSELECT_ERR;
  if (flags && a->count < a->capacity) {
    a->fds[a->count].fd = fd;
    a->fds[a->count].flags = flags;
    a->count++;
  }
  return ST_CONTINUE;
}

/* Helpers used with st_foreach to avoid compiler-specific nested functions. */
struct pick_one_state { int fd; int what; int found; };
static int st_pick_one_i(st_data_t key, st_data_t val, st_data_t argp) {
  struct pick_one_state *s = (struct pick_one_state *)argp;
  s->fd = (int)key;
  s->what = (int)val;
  s->found = 1;
  return ST_STOP;
}

static VALUE multi_socket_create_io_mode(int fd, VALUE mode_str) {
#if defined(RB_PASS_KEYWORDS)
  /* Construct IO atomically with autoclose: false so an async exception
   * between IO.for_fd and io.autoclose= cannot leave an unreferenced IO that
   * closes libcurl's descriptor on GC. */
  VALUE kwargs = rb_hash_new();
  VALUE argv[3];
  rb_hash_aset(kwargs, sym_autoclose, Qfalse);
  argv[0] = INT2NUM(fd);
  argv[1] = mode_str;
  argv[2] = kwargs;
  return rb_funcallv_kw(rb_cIO, idForFd, 3, argv, RB_PASS_KEYWORDS);
#else
  VALUE io = rb_funcall(rb_cIO, idForFd, 2, INT2NUM(fd), mode_str);
  rb_funcall(io, idAutocloseEq, 1, Qfalse);
  return io;
#endif
}

static VALUE multi_socket_io_for_fd(multi_socket_ctx *ctx, int fd) {
  st_data_t val = 0;
  VALUE io = Qnil;
  if (ctx->rbcm && ctx->rbcm->socket_io_cache &&
      st_lookup(ctx->rbcm->socket_io_cache, (st_data_t)fd, &val)) {
    io = (VALUE)val;
  }
  if (NIL_P(io)) {
    /* On POSIX, IO.for_fd with nil mode uses the descriptor's access mode.
     * This covers sockets and unidirectional pipes in one call. */
    io = multi_socket_create_io_mode(fd, Qnil);
    if (ctx->rbcm && ctx->rbcm->socket_io_cache) {
      st_insert(ctx->rbcm->socket_io_cache, (st_data_t)fd, (st_data_t)io);
      CURB_OBJ_WRITTEN(ctx->multi, Qundef, io);
    }
  }
  return io;
}

struct io_for_fd_args { multi_socket_ctx *ctx; int fd; };
static VALUE multi_socket_io_for_fd_protected(VALUE argp) {
  struct io_for_fd_args *a = (struct io_for_fd_args *)argp;
  return multi_socket_io_for_fd(a->ctx, a->fd);
}

#ifdef CURB_SOCKET_POLLER
static VALUE multi_socket_poller_io(VALUE self, multi_socket_ctx *ctx) {
  if (NIL_P(ctx->rbcm->socket_poller_io)) {
    /* The drive loop's ensure closes poller_fd itself. */
    VALUE poller_io = multi_socket_create_io_mode(ctx->poller_fd, str_mode_r);
    CURB_OBJ_WRITE(self, &ctx->rbcm->socket_poller_io, poller_io);
  }
  return ctx->rbcm->socket_poller_io;
}

/*
 * Report readiness the way select() does: an error or hangup marks the socket
 * ready for whatever libcurl is waiting on, and libcurl then observes the
 * condition from the read or write itself. (CURL_CSELECT_ERR would make it
 * fail the transfer outright, even with response data still buffered.)
 */
static int multi_socket_poller_flags(int ready_in, int ready_out, int failed, int what) {
  int flags = 0;

  if (ready_in) flags |= CURL_CSELECT_IN;
  if (ready_out) flags |= CURL_CSELECT_OUT;
  if (failed) flags |= multi_socket_cselect_flags_for_curl_poll(what);

  return flags;
}

static void multi_socket_poller_act(ruby_curl_multi *rbcm, multi_socket_ctx *ctx, int fd, int ready_in, int ready_out, int failed, int *dispatched) {
  st_data_t what;
  int flags;
  CURLMcode mrc;

  /* An earlier action in this batch may have made libcurl drop the socket. */
  if (!st_lookup(ctx->sock_map, (st_data_t)fd, &what)) return;

  flags = multi_socket_poller_flags(ready_in, ready_out, failed, (int)what);
  if (!flags) return;

#if CURB_SOCKET_DEBUG
  {
    char b[32];
    curb_debugf("[curb.socket] poller socket_action fd=%d flags=%s", fd, cselect_flags_str(flags, b, sizeof(b)));
  }
#endif
  mrc = curl_multi_socket_action(rbcm->handle, (curl_socket_t)fd, flags, &rbcm->running);
  if (mrc != CURLM_OK) raise_curl_multi_error_exception(mrc);
  (*dispatched)++;
}

/* Collect pending poller events without blocking and hand each ready socket
 * to libcurl. Returns the number of socket actions performed. */
static int multi_socket_poller_dispatch(ruby_curl_multi *rbcm, multi_socket_ctx *ctx) {
  int dispatched = 0;
  int rounds = 0;
  /* kqueue reports read and write readiness as separate events. */
  int max_rounds = (int)((ctx->sock_map->num_entries * 2) / CURB_SOCKET_POLLER_BATCH) + 1;
  int n, i;

  do {
#if defined(CURB_SOCKET_POLLER_EPOLL)
    struct epoll_event events[CURB_SOCKET_POLLER_BATCH];
    n = epoll_wait(ctx->poller_fd, events, CURB_SOCKET_POLLER_BATCH, 0);
    if (n < 0) {
      if (errno != EINTR) rb_sys_fail("epoll_wait");
      n = 0;
    }
    for (i = 0; i < n; i++) {
      uint32_t ev = events[i].events;
      multi_socket_poller_act(rbcm, ctx, events[i].data.fd,
                              (ev & EPOLLIN) != 0, (ev & EPOLLOUT) != 0,
                              (ev & (EPOLLERR | EPOLLHUP)) != 0, &dispatched);
    }
#else
    struct kevent events[CURB_SOCKET_POLLER_BATCH];
    struct timespec no_wait = {0, 0};
    n = kevent(ctx->poller_fd, NULL, 0, events, CURB_SOCKET_POLLER_BATCH, &no_wait);
    if (n < 0) {
      if (errno != EINTR) rb_sys_fail("kevent");
      n = 0;
    }
    for (i = 0; i < n; i++) {
      if (events[i].flags & EV_ERROR) continue;
      multi_socket_poller_act(rbcm, ctx, (int)events[i].ident,
                              events[i].filter == EVFILT_READ, events[i].filter == EVFILT_WRITE,
                              0, &dispatched);
    }
#endif
  } while (n == CURB_SOCKET_POLLER_BATCH && ++rounds < max_rounds);

  return dispatched;
}

/* Wait for any tracked socket through the scheduler's io_wait hook on the
 * poller descriptor, then dispatch whatever became ready. */
static int multi_socket_poller_wait(VALUE self, ruby_curl_multi *rbcm, multi_socket_ctx *ctx, VALUE scheduler, struct timeval *tv) {
  VALUE io = multi_socket_poller_io(self, ctx);
  double timeout_s = (double)tv->tv_sec + ((double)tv->tv_usec / 1e6);

  /* The hook's return value varies across schedulers; the non-blocking
   * dispatch below is the source of truth for what is ready. */
  curb_fiber_scheduler_io_wait(scheduler, io, INT2NUM(RB_WAITFD_IN), rb_float_new(timeout_s));
  return multi_socket_poller_dispatch(rbcm, ctx);
}
#endif

#if defined(HAVE_RB_FIBER_SCHEDULER_IO_SELECT) && defined(HAVE_RB_FIBER_SCHEDULER_CURRENT)
struct build_io_select_arrays_args {
  multi_socket_ctx *ctx;
  VALUE readables;
  VALUE writables;
  VALUE exceptables;
  int failed;
  int state;
};

static int build_io_select_arrays_i(st_data_t key, st_data_t val, st_data_t argp) {
  struct build_io_select_arrays_args *a = (struct build_io_select_arrays_args *)argp;
  int fd = (int)key;
  int what = (int)val;
  struct io_for_fd_args io_args = { a->ctx, fd };
  int io_state = 0;
  VALUE io;

  if (!multi_socket_fd_valid_p(fd)) {
    a->failed = 1;
    return ST_STOP;
  }

  io = rb_protect(multi_socket_io_for_fd_protected, (VALUE)&io_args, &io_state);
  if (io_state || NIL_P(io)) {
    if (io_state) {
      a->state = io_state;
    }
    a->failed = 1;
    return ST_STOP;
  }

  if (what == CURL_POLL_IN || what == CURL_POLL_INOUT) rb_ary_push(a->readables, io);
  if (what == CURL_POLL_OUT || what == CURL_POLL_INOUT) rb_ary_push(a->writables, io);
  rb_ary_push(a->exceptables, io);

  return ST_CONTINUE;
}

#ifdef HAVE_RB_IO_DESCRIPTOR
static VALUE multi_socket_io_descriptor_protected(VALUE io) {
  return INT2NUM(rb_io_descriptor(io));
}

static int merge_ready_io_array(VALUE ary, int flag, st_table *sock_map, struct ready_fd *fds, int capacity, int *count) {
  long i, len;
  if (!RB_TYPE_P(ary, T_ARRAY)) return 0;
  len = RARRAY_LEN(ary);
  for (i = 0; i < len; i++) {
    VALUE io = rb_ary_entry(ary, i);
    VALUE fd_val;
    int fd, j, state = 0;
    if (!RB_TYPE_P(io, T_FILE)) continue;
    fd_val = rb_protect(multi_socket_io_descriptor_protected, io, &state);
    if (state != 0) return state;
    fd = NUM2INT(fd_val);
    if (fd < 0 || !st_lookup(sock_map, (st_data_t)fd, NULL)) continue;
    for (j = 0; j < *count; j++) {
      if (fds[j].fd == fd) {
        fds[j].flags |= flag;
        break;
      }
    }
    if (j == *count && *count < capacity) {
      fds[*count].fd = fd;
      fds[*count].flags = flag;
      (*count)++;
    }
  }
  return 0;
}
#else
struct collect_io_select_ready_args {
  multi_socket_ctx *ctx;
  VALUE readables;
  VALUE writables;
  VALUE exceptables;
  struct ready_fd *fds;
  int capacity;
  int count;
};

static int collect_io_select_ready_i(st_data_t key, st_data_t val, st_data_t argp) {
  (void)val;
  struct collect_io_select_ready_args *a = (struct collect_io_select_ready_args *)argp;
  st_data_t io_val = 0;
  VALUE io = Qnil;
  int flags = 0;

  if (a->ctx->rbcm && a->ctx->rbcm->socket_io_cache &&
      st_lookup(a->ctx->rbcm->socket_io_cache, key, &io_val)) {
    io = (VALUE)io_val;
  }
  if (NIL_P(io)) return ST_CONTINUE;
  if (RTEST(rb_ary_includes(a->readables, io))) flags |= CURL_CSELECT_IN;
  if (RTEST(rb_ary_includes(a->writables, io))) flags |= CURL_CSELECT_OUT;
  if (RTEST(rb_ary_includes(a->exceptables, io))) flags |= CURL_CSELECT_ERR;

  if (flags && a->count < a->capacity) {
    a->fds[a->count].fd = (int)key;
    a->fds[a->count].flags = flags;
    a->count++;
  }

  return ST_CONTINUE;
}

static VALUE collect_io_select_ready_protected(VALUE argp) {
  struct collect_io_select_ready_args *d = (struct collect_io_select_ready_args *)argp;
  if (!RB_TYPE_P(d->readables, T_ARRAY)) d->readables = rb_ary_new();
  if (!RB_TYPE_P(d->writables, T_ARRAY)) d->writables = rb_ary_new();
  if (!RB_TYPE_P(d->exceptables, T_ARRAY)) d->exceptables = rb_ary_new();
  if (d->ctx->sock_map) {
    st_foreach(d->ctx->sock_map, collect_io_select_ready_i, (st_data_t)d);
  }
  return Qnil;
}
#endif
#endif

static void rb_curl_multi_socket_drive(VALUE self, ruby_curl_multi *rbcm, multi_socket_ctx *ctx, VALUE block) {
  CURLMcode mrc;
  /* Looking up the Ractor-local default costs two method calls; read it once
   * per drive rather than on every wait. */
  const long default_timeout_ms = curb_multi_default_timeout();

  do {
    /* Prime the state: let libcurl act on timeouts to set up sockets. */
    mrc = curl_multi_socket_action(rbcm->handle, CURL_SOCKET_TIMEOUT, 0, &rbcm->running);
    if (mrc != CURLM_OK) raise_curl_multi_error_exception(mrc);
    curb_debugf("[curb.socket] drive: initial socket_action timeout -> mrc=%d running=%d", mrc, rbcm->running);
    rb_curl_multi_read_info(self, rbcm->handle);
    rb_curl_multi_yield_if_given(self, block);

    while (rbcm->running) {
    struct timeval tv = {0, 0};
    long wait_ms = default_timeout_ms;

    if (multi_socket_timer_due(ctx)) {
      ctx->timeout_deadline_ms = -1;
      mrc = curl_multi_socket_action(rbcm->handle, CURL_SOCKET_TIMEOUT, 0, &rbcm->running);
      curb_debugf("[curb.socket] socket_action timeout(due) -> mrc=%d running=%d", mrc, rbcm->running);
      if (mrc != CURLM_OK) raise_curl_multi_error_exception(mrc);
      rb_curl_multi_read_info(self, rbcm->handle);
      rb_curl_multi_yield_if_given(self, block);
      if (rbcm->running && multi_socket_timer_due(ctx)) {
        /* A repeatedly rearmed 0ms timer must still let sibling fibers run. */
        curb_multi_scheduler_yield();
      }
      continue;
    }

    if (ctx->timeout_deadline_ms >= 0) {
      long long remaining_ms = ctx->timeout_deadline_ms - multi_socket_current_time_ms();
      if (remaining_ms < wait_ms) wait_ms = remaining_ms < 0 ? 0 : (long)remaining_ms;
    }
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;

    int count_tracked = ctx->sock_map ? (int)ctx->sock_map->num_entries : 0;

    curb_debugf("[curb.socket] wait phase: tracked_fds=%d tv=%ld.%06ld", count_tracked, (long)tv.tv_sec, (long)tv.tv_usec);

    int did_timeout = 0;
    int any_ready = 0;
    int ready_flags = 0;
    int wait_fd = -1;
    int wait_what = 0;

	    int handled_wait = 0;
#ifdef CURB_SOCKET_POLLER
	    if (count_tracked > 0 && ctx->poller_fd >= 0) {
	      VALUE scheduler = curb_fiber_scheduler_current();
	      if (scheduler != Qnil) {
	        /* Ready sockets are dispatched inside, so any_ready stays 0 and
	         * the single-fd dispatch below is skipped. */
	        int dispatched = multi_socket_poller_wait(self, rbcm, ctx, scheduler, &tv);
	        curb_debugf("[curb.socket] poller wait dispatched=%d", dispatched);
	        did_timeout = !dispatched && multi_socket_timer_due(ctx);
	        handled_wait = 1;
	      }
	    }
#endif
	    if (!handled_wait && count_tracked > 0 && ctx->sock_map) {
	      /* Find a representative fd to wait on when not using the kernel poller. */
	      struct pick_one_state st = { -1, 0, 0 };
	      st_foreach(ctx->sock_map, st_pick_one_i, (st_data_t)&st);
	      if (st.found) { wait_fd = st.fd; wait_what = st.what; }
	    }
	    if (handled_wait) {
	      /* The poller already waited and dispatched. */
	    } else if (count_tracked > 1) {
#if defined(HAVE_RB_FIBER_SCHEDULER_IO_SELECT) && defined(HAVE_RB_FIBER_SCHEDULER_CURRENT)
	      {
	        VALUE scheduler = curb_fiber_scheduler_current();
	        if (scheduler != Qnil) {
	          VALUE readables = rb_ary_new();
	          VALUE writables = rb_ary_new();
	          VALUE exceptables = rb_ary_new();
	          struct build_io_select_arrays_args build_args = { ctx, readables, writables, exceptables, 0, 0 };
	          st_foreach(ctx->sock_map, build_io_select_arrays_i, (st_data_t)&build_args);
	          if (build_args.state) rb_jump_tag(build_args.state);
	          if (!build_args.failed) {
	            double timeout_s = (double)tv.tv_sec + ((double)tv.tv_usec / 1e6);
	            VALUE timeout = rb_float_new(timeout_s);
	            VALUE ready = rb_fiber_scheduler_io_select(scheduler, readables, writables, exceptables, timeout);
	            if (UNDEF_P(ready)) {
	              /* The scheduler does not implement the optional io_select hook:
	               * rb_fiber_scheduler_io_select returns Qundef immediately.
	               * Leave handled_wait unset so the io_wait fallback below can
	               * perform a cooperative wait. */
	              curb_debugf("[curb.socket] scheduler io_select not implemented; falling back to io_wait");
	            } else {
	              handled_wait = 1;
	              any_ready = RB_TYPE_P(ready, T_ARRAY);
	              did_timeout = !any_ready && multi_socket_timer_due(ctx);
	              if (any_ready) {
	                VALUE ready_readables = rb_ary_entry(ready, 0);
	                VALUE ready_writables = rb_ary_entry(ready, 1);
	                VALUE ready_exceptables = rb_ary_entry(ready, 2);
	                int current_tracked = ctx->sock_map ? (int)ctx->sock_map->num_entries : 0;
	                int ready_cap = current_tracked > 0 ? current_tracked : 1;
	                struct ready_fd *ready_fds = ALLOC_N(struct ready_fd, ready_cap);
	                int ready_count = 0;
	                int i;
#ifdef HAVE_RB_IO_DESCRIPTOR
	                if (ctx->sock_map) {
	                  int merge_state = merge_ready_io_array(ready_readables, CURL_CSELECT_IN, ctx->sock_map, ready_fds, ready_cap, &ready_count);
	                  if (merge_state == 0) {
	                    merge_state = merge_ready_io_array(ready_writables, CURL_CSELECT_OUT, ctx->sock_map, ready_fds, ready_cap, &ready_count);
	                  }
	                  if (merge_state == 0) {
	                    merge_state = merge_ready_io_array(ready_exceptables, CURL_CSELECT_ERR, ctx->sock_map, ready_fds, ready_cap, &ready_count);
	                  }
	                  if (merge_state != 0) {
	                    xfree(ready_fds);
	                    rb_jump_tag(merge_state);
	                  }
	                }
#else
	                struct collect_io_select_ready_args d = {
	                  ctx, ready_readables, ready_writables, ready_exceptables, ready_fds, ready_cap, 0
	                };
	                int collect_state = 0;
	                rb_protect(collect_io_select_ready_protected, (VALUE)&d, &collect_state);
	                if (collect_state != 0) {
	                  xfree(ready_fds);
	                  rb_jump_tag(collect_state);
	                }
	                ready_count = d.count;
#endif
	                any_ready = (ready_count > 0);
	                did_timeout = !any_ready && multi_socket_timer_due(ctx);
	                for (i = 0; i < ready_count; i++) {
	                  if (!ctx->sock_map || !st_lookup(ctx->sock_map, (st_data_t)ready_fds[i].fd, NULL)) {
	                    continue;
	                  }
	                  mrc = curl_multi_socket_action(rbcm->handle, (curl_socket_t)ready_fds[i].fd, ready_fds[i].flags, &rbcm->running);
	                  if (mrc != CURLM_OK) {
	                    xfree(ready_fds);
	                    raise_curl_multi_error_exception(mrc);
	                  }
	                }
	                xfree(ready_fds);
	              }
	            }
	          }
	        }
	      }
#endif
	      /* Ruby versions without the public io_select C API, and newer
	       * schedulers that omit the optional hook, wait cooperatively on one
	       * representative descriptor, then use a zero-time select below to
	       * collect readiness across the whole set. */
	      if (!handled_wait && wait_fd >= 0) {
	        VALUE scheduler = curb_fiber_scheduler_current();
	        if (scheduler != Qnil) {
	          if (!multi_socket_fd_valid_p(wait_fd)) {
	            multi_socket_forget_fd(ctx, wait_fd);
	            did_timeout = 1;
	            handled_wait = 1;
	          } else {
	            struct io_for_fd_args io_args = { ctx, wait_fd };
	            int io_state = 0;
	            VALUE io = rb_protect(multi_socket_io_for_fd_protected, (VALUE)&io_args, &io_state);
	            if (io_state) rb_jump_tag(io_state);
	            if (!NIL_P(io)) {
	              int events = multi_socket_wait_events_for_curl_poll(wait_what);
	              double timeout_s = (double)tv.tv_sec + ((double)tv.tv_usec / 1e6);
	              curb_fiber_scheduler_io_wait(scheduler, io, INT2NUM(events), rb_float_new(timeout_s));
	              tv.tv_sec = 0;
	              tv.tv_usec = 0;
	            }
	          }
	        }
	      }
	      if (!handled_wait) {
	        /* Multi-fd select. After the scheduler io_wait fallback above, tv is
	         * zero and this only polls the complete descriptor set. Without a
	         * scheduler it performs the normal GVL-releasing wait. */
	        rb_fdset_t rfds, wfds, efds;
	        rb_fd_init(&rfds); rb_fd_init(&wfds); rb_fd_init(&efds);
	        int maxfd = -1;
	        rb_fdset_from_sockmap(ctx->sock_map, &rfds, &wfds, &efds, &maxfd);
	        int rc = rb_thread_fd_select(maxfd + 1, &rfds, &wfds, &efds, &tv);
	        curb_debugf("[curb.socket] rb_thread_fd_select(multi) rc=%d maxfd=%d", rc, maxfd);
	        if (rc < 0) {
	          rb_fd_term(&rfds); rb_fd_term(&wfds); rb_fd_term(&efds);
	          if (errno != EINTR) rb_raise(rb_eRuntimeError, "select(): %s", strerror(errno));
	          continue;
	        }
	        any_ready = (rc > 0);
	        did_timeout = (rc == 0 && multi_socket_timer_due(ctx));
	        if (any_ready) {
	          struct ready_fd *ready_fds = ALLOC_N(struct ready_fd, count_tracked);
	          struct collect_ready_fd_args d;
	          int i;
	          d.r = &rfds;
	          d.w = &wfds;
	          d.e = &efds;
	          d.fds = ready_fds;
	          d.capacity = count_tracked;
	          d.count = 0;
	          st_foreach(ctx->sock_map, collect_ready_fd_i, (st_data_t)&d);
	          for (i = 0; i < d.count; i++) {
	            mrc = curl_multi_socket_action(rbcm->handle, (curl_socket_t)d.fds[i].fd, d.fds[i].flags, &rbcm->running);
	            if (mrc != CURLM_OK) {
	              xfree(ready_fds);
	              rb_fd_term(&rfds); rb_fd_term(&wfds); rb_fd_term(&efds);
	              raise_curl_multi_error_exception(mrc);
	            }
	          }
	          xfree(ready_fds);
	        }
	        rb_fd_term(&rfds); rb_fd_term(&wfds); rb_fd_term(&efds);
	        handled_wait = 1;
	      }
	    } else if (count_tracked == 1) {
      {
        VALUE scheduler = curb_fiber_scheduler_current();
        if (scheduler != Qnil) {
          int scheduler_wait_handled = 0;
          int events = 0;
          if (wait_fd >= 0) {
            events = multi_socket_wait_events_for_curl_poll(wait_what);
          }
          double timeout_s = (double)tv.tv_sec + ((double)tv.tv_usec / 1e6);
          VALUE timeout = rb_float_new(timeout_s);
          if (wait_fd < 0) {
            /* No pollable fd yet: sleep via the scheduler's kernel_sleep so
             * sibling fibers keep running while libcurl gets ready. */
            curb_multi_scheduler_sleep(&tv);
            did_timeout = multi_socket_timer_due(ctx);
            scheduler_wait_handled = 1;
          } else if (!multi_socket_fd_valid_p(wait_fd)) {
            multi_socket_forget_fd(ctx, wait_fd);
            did_timeout = 1;
            scheduler_wait_handled = 1;
          } else {
            struct io_for_fd_args io_args = { ctx, wait_fd };
            int io_state = 0;
            VALUE io = rb_protect(multi_socket_io_for_fd_protected, (VALUE)&io_args, &io_state);
            if (io_state) rb_jump_tag(io_state);
            if (NIL_P(io)) {
              any_ready = 0;
            } else {
              VALUE ready = curb_fiber_scheduler_io_wait(scheduler, io, INT2NUM(events), timeout);
              scheduler_wait_handled = 1;
              any_ready = (ready != Qfalse && !NIL_P(ready));
              did_timeout = !any_ready && multi_socket_timer_due(ctx);
              if (any_ready) {
                if (ready == Qtrue) {
                  ready_flags = multi_socket_cselect_flags_for_curl_poll(wait_what);
                } else if (CURB_INTEGER_P(ready)) {
                  ready_flags = multi_socket_cselect_flags_for_wait_events(NUM2INT(ready));
                  if (ready_flags == 0) {
                    any_ready = 0;
                    did_timeout = multi_socket_timer_due(ctx);
                  }
                } else {
                  ready_flags = multi_socket_cselect_flags_for_curl_poll(wait_what);
                }
              }
            }
          }
          if (scheduler_wait_handled) handled_wait = 1;
        }
      }
#if defined(HAVE_RB_WAIT_FOR_SINGLE_FD)
      if (!handled_wait && wait_fd >= 0) {
        int ev = multi_socket_wait_events_for_curl_poll(wait_what);
        int rc = rb_wait_for_single_fd(wait_fd, ev, &tv);
        curb_debugf("[curb.socket] rb_wait_for_single_fd rc=%d fd=%d ev=%d", rc, wait_fd, ev);
        if (rc < 0) {
          if (errno != EINTR) rb_raise(rb_eRuntimeError, "wait_for_single_fd(): %s", strerror(errno));
          continue;
        }
        any_ready = (rc != 0);
        did_timeout = (rc == 0 && multi_socket_timer_due(ctx));
        if (any_ready) ready_flags = multi_socket_cselect_flags_for_wait_events(rc);
        handled_wait = 1;
      }
#endif
      if (!handled_wait) {
        /* Fallback: single-fd select. */
        rb_fdset_t rfds, wfds, efds;
        rb_fd_init(&rfds); rb_fd_init(&wfds); rb_fd_init(&efds);
        int maxfd = -1;
        if (wait_fd >= 0) {
          if (wait_what == CURL_POLL_IN || wait_what == CURL_POLL_INOUT) rb_fd_set(wait_fd, &rfds);
          if (wait_what == CURL_POLL_OUT || wait_what == CURL_POLL_INOUT) rb_fd_set(wait_fd, &wfds);
          rb_fd_set(wait_fd, &efds);
          maxfd = wait_fd;
        }
        int rc = rb_thread_fd_select(maxfd + 1, &rfds, &wfds, &efds, &tv);
        curb_debugf("[curb.socket] rb_thread_fd_select(single) rc=%d fd=%d", rc, wait_fd);
        if (rc < 0) {
          rb_fd_term(&rfds); rb_fd_term(&wfds); rb_fd_term(&efds);
          if (errno != EINTR) rb_raise(rb_eRuntimeError, "select(): %s", strerror(errno));
          continue;
        }
        any_ready = (rc > 0);
        did_timeout = (rc == 0 && multi_socket_timer_due(ctx));
        if (any_ready && wait_fd >= 0) {
          if (rb_fd_isset(wait_fd, &rfds)) ready_flags |= CURL_CSELECT_IN;
          if (rb_fd_isset(wait_fd, &wfds)) ready_flags |= CURL_CSELECT_OUT;
          if (rb_fd_isset(wait_fd, &efds)) ready_flags |= CURL_CSELECT_ERR;
        }
        rb_fd_term(&rfds); rb_fd_term(&wfds); rb_fd_term(&efds);
      }
    } else { /* count_tracked == 0 */
      /* No sockets exposed yet (e.g. libcurl's threaded resolver doing DNS):
       * sleep via the scheduler's kernel_sleep when one is active so sibling
       * fibers keep running, otherwise a plain thread wait. */
      curb_multi_scheduler_sleep(&tv);
      /* libcurl can report active work without a socket callback or deadline;
       * drive the timeout socket after the sleep so the state machine does
       * not stall indefinitely. */
      did_timeout = 1;
    }

    if (did_timeout) {
      ctx->timeout_deadline_ms = -1;
      mrc = curl_multi_socket_action(rbcm->handle, CURL_SOCKET_TIMEOUT, 0, &rbcm->running);
      curb_debugf("[curb.socket] socket_action timeout -> mrc=%d running=%d", mrc, rbcm->running);
      if (mrc != CURLM_OK) raise_curl_multi_error_exception(mrc);
    } else if (any_ready) {
      if (count_tracked == 1 && wait_fd >= 0) {
        int flags = ready_flags;
        if (flags == 0) flags = multi_socket_cselect_flags_for_curl_poll(wait_what);
#if CURB_SOCKET_DEBUG
        {
          char b[32];
          curb_debugf("[curb.socket] socket_action fd=%d flags=%s", wait_fd, cselect_flags_str(flags, b, sizeof(b)));
        }
#endif
        mrc = curl_multi_socket_action(rbcm->handle, (curl_socket_t)wait_fd, flags, &rbcm->running);
        curb_debugf("[curb.socket] socket_action -> mrc=%d running=%d", mrc, rbcm->running);
        if (mrc != CURLM_OK) raise_curl_multi_error_exception(mrc);
      }
    }

    rb_curl_multi_read_info(self, rbcm->handle);
    curb_debugf("[curb.socket] processed completions; running=%d", rbcm->running);
    rb_curl_multi_yield_if_given(self, block);
    }

    /* Match the legacy perform contract: the block gets a final idle yield,
     * and work queued from that yield is driven before perform returns. */
    rb_curl_multi_read_info(self, rbcm->handle);
    rb_curl_multi_yield_if_given(self, block);
  } while (rbcm->running);
}

struct socket_drive_args { VALUE self; ruby_curl_multi *rbcm; multi_socket_ctx *ctx; VALUE block; };
static VALUE ruby_curl_multi_socket_drive_body(VALUE argp) {
  struct socket_drive_args *a = (struct socket_drive_args *)argp;
  rb_curl_multi_socket_drive(a->self, a->rbcm, a->ctx, a->block);
  return Qtrue;
}
struct socket_cleanup_args { VALUE self; ruby_curl_multi *rbcm; multi_socket_ctx *ctx; };
static VALUE multi_socket_close_io(VALUE io) {
  return rb_funcall(io, rb_intern("close"), 0);
}
static VALUE ruby_curl_multi_socket_drive_ensure(VALUE argp) {
  struct socket_cleanup_args *c = (struct socket_cleanup_args *)argp;
  if (c->rbcm && c->rbcm->handle) {
    curl_multi_setopt(c->rbcm->handle, CURLMOPT_SOCKETFUNCTION, NULL);
    curl_multi_setopt(c->rbcm->handle, CURLMOPT_SOCKETDATA, NULL);
    curl_multi_setopt(c->rbcm->handle, CURLMOPT_TIMERFUNCTION, NULL);
    curl_multi_setopt(c->rbcm->handle, CURLMOPT_TIMERDATA, NULL);
  }
  if (c->ctx && c->ctx->sock_map) {
    st_free_table(c->ctx->sock_map);
    c->ctx->sock_map = NULL;
  }
  if (c->rbcm) {
    if (c->rbcm->socket_io_cache) {
      st_free_table(c->rbcm->socket_io_cache);
      c->rbcm->socket_io_cache = NULL;
    }
    if (!NIL_P(c->rbcm->socket_poller_io)) {
      /* Let Ruby and the scheduler drop the wrapper before the descriptor
       * goes away. autoclose is off, so this leaves poller_fd open. Keep any
       * exception already propagating out of the drive loop. */
      VALUE errinfo = rb_errinfo();
      int state = 0;
      rb_protect(multi_socket_close_io, c->rbcm->socket_poller_io, &state);
      rb_set_errinfo(errinfo);
      c->rbcm->socket_poller_io = Qnil;
    }
  }
  if (c->ctx && c->ctx->poller_fd >= 0) {
    close(c->ctx->poller_fd);
    c->ctx->poller_fd = -1;
  }
  return Qnil;
}

static VALUE ruby_curl_multi_socket_perform_impl(int argc, VALUE *argv, VALUE self) {
  ruby_curl_multi *rbcm;
  VALUE block = Qnil;
  rb_scan_args(argc, argv, "0&", &block);

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  ruby_curl_multi_ensure_handle(self, rbcm);
  if (!rb_ivar_defined(self, id_deferred_exception_ivar)) {
    clear_multi_deferred_exception_source_id_if_any(self);
  }

#ifdef CURB_SOCKET_POLLER
  /* Check scheduler presence before allocating native tables so a Ruby-level
   * Fiber.scheduler call on Ruby 3.0 cannot leak ctx.sock_map if it raises. */
  int use_poller = (curb_fiber_scheduler_current() != Qnil);
#endif

  multi_socket_ctx ctx;
  ctx.multi = self;
  ctx.rbcm = rbcm;
  ctx.sock_map = st_init_numtable();
  if (!ctx.sock_map) {
    rb_raise(rb_eNoMemError, "Failed to allocate socket map");
  }
  ctx.timeout_deadline_ms = -1;
  ctx.poller_fd = -1;
  if (rbcm->socket_io_cache) {
    st_free_table(rbcm->socket_io_cache);
    rbcm->socket_io_cache = NULL;
  }
  rbcm->socket_io_cache = st_init_numtable();
  if (!rbcm->socket_io_cache) {
    st_free_table(ctx.sock_map);
    rb_raise(rb_eNoMemError, "Failed to allocate socket IO cache");
  }
  rbcm->socket_poller_io = Qnil;
#ifdef CURB_SOCKET_POLLER
  /* Only fiber-scheduler waits use the poller; thread-level waits keep using
   * rb_thread_fd_select. If it cannot be created the loop falls back to the
   * io_select/io_wait paths. */
  if (use_poller) {
    ctx.poller_fd = multi_socket_poller_create();
  }
#endif

  /* install socket/timer callbacks */
  curl_multi_setopt(rbcm->handle, CURLMOPT_SOCKETFUNCTION, multi_socket_cb);
  curl_multi_setopt(rbcm->handle, CURLMOPT_SOCKETDATA, &ctx);
  curl_multi_setopt(rbcm->handle, CURLMOPT_TIMERFUNCTION, multi_timer_cb);
  curl_multi_setopt(rbcm->handle, CURLMOPT_TIMERDATA, &ctx);

  /* run using socket action loop with ensure-cleanup */
  struct socket_drive_args body_args = { self, rbcm, &ctx, block };
  struct socket_cleanup_args ensure_args = { self, rbcm, &ctx };
  rb_ensure(ruby_curl_multi_socket_drive_body, (VALUE)&body_args, ruby_curl_multi_socket_drive_ensure, (VALUE)&ensure_args);

  /* finalize */
  if (curb_multi_autoclose_enabled()) {
    rbcm->allow_close_during_perform = 1;
    rb_funcall(self, idAutoclose, 0);
    rbcm->allow_close_during_perform = 0;
  }

  return Qtrue;
}
#endif /* socket-action implementation */

#ifdef _WIN32
void create_crt_fd(fd_set *os_set, fd_set *crt_set)
{
  int i;
  crt_set->fd_count = os_set->fd_count;
  for (i = 0; i < os_set->fd_count; i++) {
    WSAPROTOCOL_INFO wsa_pi;
    // dupicate the SOCKET
    int r = WSADuplicateSocket(os_set->fd_array[i], GetCurrentProcessId(), &wsa_pi);
    SOCKET s = WSASocket(wsa_pi.iAddressFamily, wsa_pi.iSocketType, wsa_pi.iProtocol, &wsa_pi, 0, 0);
    // create the CRT fd so ruby can get back to the SOCKET
    int fd = _open_osfhandle(s, O_RDWR|O_BINARY);
    os_set->fd_array[i] = s;
    crt_set->fd_array[i] = fd;
  }
}

void cleanup_crt_fd(fd_set *os_set, fd_set *crt_set)
{
  int i;
  for (i = 0; i < os_set->fd_count; i++) {
    // cleanup the CRT fd
    _close(crt_set->fd_array[i]);
    // cleanup the duplicated SOCKET
    closesocket(os_set->fd_array[i]);
  }
}
#endif

/* curb_select is only needed when rb_thread_fd_select is NOT available */
#if !defined(HAVE_RB_THREAD_FD_SELECT) && (defined(HAVE_RB_THREAD_BLOCKING_REGION) || defined(HAVE_RB_THREAD_CALL_WITHOUT_GVL))
struct _select_set {
  int maxfd;
  fd_set *fdread, *fdwrite, *fdexcep;
  struct timeval *tv;
};

static VALUE curb_select(void *args) {
  struct _select_set* set = args;
  int rc = select(set->maxfd, set->fdread, set->fdwrite, set->fdexcep, set->tv);
  return INT2FIX(rc);
}

#ifdef HAVE_RB_THREAD_CALL_WITHOUT_GVL
static void *curb_select_without_gvl(void *args) {
  struct _select_set* set = args;
  int rc = select(set->maxfd, set->fdread, set->fdwrite, set->fdexcep, set->tv);
  return (void *)(intptr_t)rc;
}
#endif
#endif

/*
 * call-seq:
 * multi = Curl::Multi.new
 * easy1 = Curl::Easy.new('url')
 * easy2 = Curl::Easy.new('url')
 *
 * multi.add(easy1)
 * multi.add(easy2)
 *
 * multi.perform do
 *  # while idle other code my execute here
 * end
 *
 * Run multi handles, looping selecting when data can be transfered
 */
static VALUE ruby_curl_multi_perform_impl(int argc, VALUE *argv, VALUE self) {
  CURLMcode mcode;
  ruby_curl_multi *rbcm;
  long timeout_milliseconds;
  long default_timeout_ms;
  VALUE block = Qnil;
#ifndef CURB_USE_MULTI_POLL
  int maxfd, rc = -1;
  fd_set fdread, fdwrite, fdexcep;
#ifdef _WIN32
  fd_set crt_fdread, crt_fdwrite, crt_fdexcep;
#endif
  struct timeval tv = {0, 0};
  struct timeval tv_100ms = {0, 100000};
#if !defined(HAVE_RB_THREAD_FD_SELECT) && (defined(HAVE_RB_THREAD_BLOCKING_REGION) || defined(HAVE_RB_THREAD_CALL_WITHOUT_GVL))
  struct _select_set fdset_args;
#endif
#endif

  rb_scan_args(argc, argv, "0&", &block);

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  ruby_curl_multi_ensure_handle(self, rbcm);
  if (!rb_ivar_defined(self, id_deferred_exception_ivar)) {
    clear_multi_deferred_exception_source_id_if_any(self);
  }

  /* Looking up the Ractor-local default costs two method calls; read it once
   * per perform rather than up to twice per wait-loop iteration. */
  default_timeout_ms = curb_multi_default_timeout();
  timeout_milliseconds = default_timeout_ms;

#if defined(CURB_USE_MULTI_POLL)
  if (rbcm->ruby_io_callbacks == 0 && block == Qnil) {
    /* Drive perform + poll in a single GVL-free call until at least one
     * transfer completes or a Ruby interrupt wakes us. */
    struct multi_drive_gvl_args drive_args;
    drive_args.handle = rbcm->handle;
    drive_args.still_running = &(rbcm->running);
    drive_args.active_count = rbcm->active;
    drive_args.default_timeout_ms = default_timeout_ms;
    drive_args.single_step = 0;
    drive_args.poll_first = 0;
    drive_args.unblocked = 0;
    drive_args.code = CURLM_OK;
    rb_thread_call_without_gvl(curb_multi_drive_without_gvl, &drive_args,
                               curb_multi_drive_ubf, &drive_args);
    if (drive_args.code != CURLM_OK) {
      raise_curl_multi_error_exception(drive_args.code);
    }
  } else
#endif
  {
    // Run curl_multi_perform for the first time to get the ball rolling
    rb_curl_multi_run( self, rbcm, &(rbcm->running) );
  }

  // Check the easy handles for new messages one more time before yielding
  // control to passed ruby block.
  //
  // This call will block until all queued messages are processed and if any
  // handle completed the transfer we will run the on_complete callback here too.
  rb_curl_multi_read_info( self, rbcm->handle );

  // There are no more messages to handle by curl and we can run the ruby block
  // passed to perform method.
  // When the block completes curl will resume.
  rb_curl_multi_yield_if_given(self, block);

  do {
    while (rbcm->running) {
#if defined(CURB_USE_MULTI_POLL)
      if (rbcm->ruby_io_callbacks == 0) {
        struct multi_drive_gvl_args drive_args;
        drive_args.handle = rbcm->handle;
        drive_args.still_running = &(rbcm->running);
        drive_args.active_count = rbcm->active;
        drive_args.default_timeout_ms = default_timeout_ms;
        drive_args.single_step = (block != Qnil) ? 1 : 0;
        drive_args.poll_first = (block != Qnil) ? 1 : 0;
        drive_args.unblocked = 0;
        drive_args.code = CURLM_OK;
        rb_thread_call_without_gvl(curb_multi_drive_without_gvl, &drive_args,
                                   curb_multi_drive_ubf, &drive_args);
        if (drive_args.code != CURLM_OK) {
          raise_curl_multi_error_exception(drive_args.code);
        }
        rb_curl_multi_read_info(self, rbcm->handle);
        rb_curl_multi_yield_if_given(self, block);
        continue;
      }
#endif
#ifdef HAVE_CURL_MULTI_TIMEOUT
      /* get the curl suggested time out */
      mcode = curl_multi_timeout(rbcm->handle, &timeout_milliseconds);
      if (mcode != CURLM_OK) {
        raise_curl_multi_error_exception(mcode);
      }
#else
      /* libcurl doesn't have a timeout method defined, initialize to -1 we'll pick up the default later */
      timeout_milliseconds = -1;
#endif

      if (timeout_milliseconds == 0) { /* no delay */
        rb_curl_multi_run( self, rbcm, &(rbcm->running) );
        rb_curl_multi_read_info( self, rbcm->handle );
        rb_curl_multi_yield_if_given(self, block);
        /* Yield the fiber so repeated immediate curl timeouts cannot starve
         * sibling work on this thread. */
        curb_multi_scheduler_yield();
        continue;
      }

      if (timeout_milliseconds < 0 || timeout_milliseconds > default_timeout_ms) {
        timeout_milliseconds = default_timeout_ms; /* libcurl doesn't know how long to wait, use a default timeout */
                                                        /* or buggy versions libcurl sometimes reports huge timeouts... let's cap it */
      }

#if defined(CURB_USE_MULTI_POLL)
      {
        struct multi_poll_args poll_args;
        poll_args.handle     = rbcm->handle;
        poll_args.timeout_ms = timeout_milliseconds > INT_MAX ? INT_MAX : (int)timeout_milliseconds;
        poll_args.numfds     = 0;
        poll_args.code       = CURLM_OK;
        /*
         * Wait with the GVL released. curl_multi_poll sleeps for the full
         * timeout even when libcurl has no sockets to watch, so no separate
         * idle sleep is needed. Pending interrupts are checked when
         * rb_thread_call_without_gvl returns. Like rb_thread_fd_select, this
         * wait does not consult the fiber scheduler; perform routes to the
         * socket-action loop when a scheduler is active.
         */
        rb_thread_call_without_gvl(curb_multi_poll_without_gvl, &poll_args,
                                   curb_multi_poll_ubf, rbcm->handle);
        if (poll_args.code != CURLM_OK) {
          raise_curl_multi_error_exception(poll_args.code);
        }
        rb_curl_multi_run(self, rbcm, &(rbcm->running));
        rb_curl_multi_read_info(self, rbcm->handle);
        rb_curl_multi_yield_if_given(self, block);
      }
#elif defined(HAVE_CURL_MULTI_WAIT) && !defined(HAVE_RB_THREAD_FD_SELECT)
      {
        struct wait_args wait_args;
        wait_args.handle     = rbcm->handle;
        wait_args.timeout_ms = timeout_milliseconds;
        wait_args.numfds     = 0;
        /*
         * Wait via curl_multi_wait with the GVL released so other Ruby
         * threads can continue to run. Like rb_thread_fd_select, this wait
         * does not consult the fiber scheduler; scheduler-aware waiting is
         * provided by the socket-action loop, which perform routes to when a
         * scheduler is active (see ruby_curl_multi_perform).
         */
        CURLMcode wait_rc;
#if defined(HAVE_RB_THREAD_CALL_WITHOUT_GVL)
        wait_rc = (CURLMcode)(intptr_t)rb_thread_call_without_gvl(
          curl_multi_wait_wrapper, &wait_args, RUBY_UBF_IO, NULL
        );
#else
        wait_rc = curl_multi_wait(rbcm->handle, NULL, 0, timeout_milliseconds, &wait_args.numfds);
#endif
        if (wait_rc != CURLM_OK) {
          raise_curl_multi_error_exception(wait_rc);
        }
        if (wait_args.numfds == 0) {
          curb_multi_scheduler_sleep(&tv_100ms);
        }
        /* Process pending transfers after waiting */
        rb_curl_multi_run(self, rbcm, &(rbcm->running));
        rb_curl_multi_read_info(self, rbcm->handle);
        rb_curl_multi_yield_if_given(self, block);
      }
#else

      /* Split into seconds and microseconds: a raw select() rejects a
       * tv_usec of 1000000 or more, which default_timeout > 1000 produced. */
      tv.tv_sec  = timeout_milliseconds / 1000;
      tv.tv_usec = (timeout_milliseconds % 1000) * 1000;

      FD_ZERO(&fdread);
      FD_ZERO(&fdwrite);
      FD_ZERO(&fdexcep);

      /* load the fd sets from the multi handle */
      mcode = curl_multi_fdset(rbcm->handle, &fdread, &fdwrite, &fdexcep, &maxfd);
      if (mcode != CURLM_OK) {
        raise_curl_multi_error_exception(mcode);
      }

      if (maxfd == -1) {
        /* libcurl recommends sleeping for 100ms */
        curb_multi_scheduler_sleep(&tv_100ms);
        rb_curl_multi_run( self, rbcm, &(rbcm->running) );
        rb_curl_multi_read_info( self, rbcm->handle );
        rb_curl_multi_yield_if_given(self, block);
        continue;
      }

#ifdef _WIN32
      create_crt_fd(&fdread, &crt_fdread);
      create_crt_fd(&fdwrite, &crt_fdwrite);
      create_crt_fd(&fdexcep, &crt_fdexcep);
#endif


#if !defined(HAVE_RB_THREAD_FD_SELECT) && (defined(HAVE_RB_THREAD_BLOCKING_REGION) || defined(HAVE_RB_THREAD_CALL_WITHOUT_GVL))
      fdset_args.maxfd = maxfd+1;
      fdset_args.fdread = &fdread;
      fdset_args.fdwrite = &fdwrite;
      fdset_args.fdexcep = &fdexcep;
      fdset_args.tv = &tv;
#endif

#ifdef HAVE_RB_THREAD_FD_SELECT
      /* Wait with the GVL released. Note rb_thread_fd_select does not consult
       * the fiber scheduler — under a scheduler, perform routes to the
       * socket-action loop instead (see ruby_curl_multi_perform). Build
       * rb_fdset_t sets. */
      {
        rb_fdset_t rfds, wfds, efds;
        rb_fd_init(&rfds);
        rb_fd_init(&wfds);
        rb_fd_init(&efds);
#ifdef _WIN32
        /* On Windows, iterate explicit fd arrays for CRT fds. */
        int i;
        for (i = 0; i < crt_fdread.fd_count; i++) rb_fd_set(crt_fdread.fd_array[i], &rfds);
        for (i = 0; i < crt_fdwrite.fd_count; i++) rb_fd_set(crt_fdwrite.fd_array[i], &wfds);
        for (i = 0; i < crt_fdexcep.fd_count; i++) rb_fd_set(crt_fdexcep.fd_array[i], &efds);
        rc = rb_thread_fd_select(0, &rfds, &wfds, &efds, &tv);
#else
        int fd;
        for (fd = 0; fd <= maxfd; fd++) {
          if (FD_ISSET(fd, &fdread)) rb_fd_set(fd, &rfds);
          if (FD_ISSET(fd, &fdwrite)) rb_fd_set(fd, &wfds);
          if (FD_ISSET(fd, &fdexcep)) rb_fd_set(fd, &efds);
        }
        rc = rb_thread_fd_select(maxfd+1, &rfds, &wfds, &efds, &tv);
#endif
        rb_fd_term(&rfds);
        rb_fd_term(&wfds);
        rb_fd_term(&efds);
      }
#elif defined(HAVE_RB_THREAD_CALL_WITHOUT_GVL)
      rc = (int)(intptr_t) rb_thread_call_without_gvl(curb_select_without_gvl, &fdset_args, RUBY_UBF_IO, 0);
#elif HAVE_RB_THREAD_BLOCKING_REGION
      rc = rb_thread_blocking_region(curb_select, &fdset_args, RUBY_UBF_IO, 0);
#else
      rc = select(maxfd+1, &fdread, &fdwrite, &fdexcep, &tv);
#endif

#ifdef _WIN32
      cleanup_crt_fd(&fdread, &crt_fdread);
      cleanup_crt_fd(&fdwrite, &crt_fdwrite);
      cleanup_crt_fd(&fdexcep, &crt_fdexcep);
#endif

      switch(rc) {
      case -1:
        if(errno != EINTR) {
          rb_raise(rb_eRuntimeError, "select(): %s", strerror(errno));
          break;
        }
      case 0: /* timeout */
      default: /* action */
        rb_curl_multi_run( self, rbcm, &(rbcm->running) );
        rb_curl_multi_read_info( self, rbcm->handle );
        rb_curl_multi_yield_if_given(self, block);
        break;
      }
#endif /* disabled curl_multi_wait: use fdsets */
    }

    rb_curl_multi_read_info( self, rbcm->handle );
    rb_curl_multi_yield_if_given(self, block);
  } while( rbcm->running );

  if (curb_multi_autoclose_enabled()) {
    rbcm->allow_close_during_perform = 1;
    rb_funcall(self, idAutoclose, 0);
    rbcm->allow_close_during_perform = 0;
  }
  return Qtrue;
}

struct multi_perform_call_args {
  int argc;
  VALUE *argv;
  VALUE self;
  VALUE result;
  VALUE (*func)(int, VALUE *, VALUE);
};

static VALUE ruby_curl_multi_perform_guard_body(VALUE argp) {
  struct multi_perform_call_args *args = (struct multi_perform_call_args *)argp;
  args->result = args->func(args->argc, args->argv, args->self);
  return args->result;
}

static VALUE ruby_curl_multi_perform_guard_ensure(VALUE self) {
  ruby_curl_multi *rbcm;
  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  rbcm->perform_active = 0;
  rbcm->perform_thread = Qnil;
  rbcm->callback_active = 0;
  rbcm->allow_close_during_perform = 0;
  return Qnil;
}

static VALUE ruby_curl_multi_with_perform_guard(int argc, VALUE *argv, VALUE self, VALUE (*func)(int, VALUE *, VALUE)) {
  ruby_curl_multi *rbcm;
  struct multi_perform_call_args args;

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  if (curb_multi_inherited_fast(rbcm)) {
    rbcm->perform_active = 0;
    rbcm->perform_thread = Qnil;
    rbcm->callback_active = 0;
    rbcm->allow_close_during_perform = 0;
  }
  if (rbcm->perform_active) {
    rb_raise(rb_eRuntimeError, "Cannot recursively perform an active Curl::Multi handle");
  }

  /* Reopening an autoclosed multi initializes its guard fields. Do this before
   * claiming ownership so repeated performs retain the full-lifetime guard. */
  ruby_curl_multi_ensure_handle(self, rbcm);
  rbcm->perform_active = 1;
  CURB_OBJ_WRITE(self, &rbcm->perform_thread, rb_thread_current());
  args.argc = argc;
  args.argv = argv;
  args.self = self;
  args.result = Qnil;
  args.func = func;

  return rb_ensure(ruby_curl_multi_perform_guard_body, (VALUE)&args,
                   ruby_curl_multi_perform_guard_ensure, self);
}

VALUE ruby_curl_multi_perform(int argc, VALUE *argv, VALUE self) {
#if defined(HAVE_CURL_MULTI_SOCKET_ACTION) && defined(HAVE_CURLMOPT_SOCKETFUNCTION) && defined(HAVE_CURLMOPT_TIMERFUNCTION) && defined(HAVE_RB_THREAD_FD_SELECT) && !defined(_WIN32)
  /*
   * The legacy fdset loop waits with rb_thread_fd_select, which releases the
   * GVL but never consults the fiber scheduler, stalling every other fiber on
   * this thread for the duration of the transfers. When the calling fiber
   * runs under a fiber scheduler, use the socket-action drive loop, which
   * waits through the scheduler's io_wait/io_select/kernel_sleep hooks.
   */
  if (curb_fiber_scheduler_current() != Qnil) {
    return ruby_curl_multi_with_perform_guard(argc, argv, self, ruby_curl_multi_socket_perform_impl);
  }
#endif
  return ruby_curl_multi_with_perform_guard(argc, argv, self, ruby_curl_multi_perform_impl);
}

/*
 * Name of the kernel event queue the socket-action loop waits on under a
 * fiber scheduler ("epoll" or "kqueue"), or nil when this build has none.
 */
static VALUE ruby_curl_multi_socket_poller(VALUE klass) {
  (void)klass;
#ifdef CURB_SOCKET_POLLER
  return rb_str_new_cstr(CURB_SOCKET_POLLER_NAME);
#else
  return Qnil;
#endif
}

#if defined(HAVE_CURL_MULTI_SOCKET_ACTION) && defined(HAVE_CURLMOPT_SOCKETFUNCTION) && defined(HAVE_CURLMOPT_TIMERFUNCTION) && defined(HAVE_RB_THREAD_FD_SELECT) && !defined(_WIN32)
VALUE ruby_curl_multi_socket_perform(int argc, VALUE *argv, VALUE self) {
  return ruby_curl_multi_with_perform_guard(argc, argv, self, ruby_curl_multi_socket_perform_impl);
}
#endif

/*
 * call-seq:
 *
 * multi.close
 * after closing the multi handle all connections will be closed and the handle will no longer be usable
 *
 */
VALUE ruby_curl_multi_close(VALUE self) {
  ruby_curl_multi *rbcm;
  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);

  if (curb_multi_inherited_strict(rbcm)) {
    rbcm->perform_active = 0;
    rbcm->perform_thread = Qnil;
    rbcm->callback_active = 0;
    rbcm->allow_close_during_perform = 0;
  }

  ruby_curl_multi_check_thread(rbcm);
  if ((rbcm->perform_active || rbcm->callback_active) && !rbcm->allow_close_during_perform) {
    rb_raise(rb_eRuntimeError, "Cannot close an active Curl::Multi handle during perform");
  }

  rb_curl_multi_detach_all(rbcm);

  if (rbcm->handle) {
    if (rb_curl_multi_same_process(rbcm)) {
      curl_multi_cleanup(rbcm->handle);
    } else {
#ifndef _WIN32
      curb_multi_close_tracked_sockets(rbcm);
#endif
      rb_curl_multi_abandon_inherited_ptr(rbcm->handle);
    }
    rbcm->handle = NULL;
  }
#ifndef _WIN32
  curb_multi_free_tracked_sockets(rbcm);
#endif

  rbcm->active = 0;
  rbcm->running = 0;
  clear_multi_deferred_exception_if_any(self);
  clear_multi_deferred_exception_source_id_if_any(self);
  return self;
}

static VALUE ruby_curl_multi_mark_closed(VALUE self) {
  ruby_curl_multi *rbcm;

  TypedData_Get_Struct(self, ruby_curl_multi, &ruby_curl_multi_data_type, rbcm);
  rbcm->closed = 1;

  return self;
}

/* GC mark: keep attached easy / cached IO VALUEs alive while associated. */
static int mark_attached_i(st_data_t key, st_data_t val, st_data_t arg) {
  VALUE obj = (VALUE)val;
  (void)key;
  (void)arg;
  if (!NIL_P(obj)) {
#if defined(HAVE_RB_GC_MARK_MOVABLE) && defined(HAVE_RB_GC_LOCATION) && defined(HAVE_RB_ST_FOREACH_WITH_REPLACE)
    rb_gc_mark_movable(obj);
#else
    rb_gc_mark(obj);
#endif
  }
  return ST_CONTINUE;
}

#if defined(HAVE_RB_GC_LOCATION) && defined(HAVE_RB_ST_FOREACH_WITH_REPLACE)
static int compact_table_check_i(st_data_t key, st_data_t val, st_data_t arg, int error) {
  VALUE orig = (VALUE)val;
  (void)key;
  (void)arg;
  (void)error;
  if (NIL_P(orig)) return ST_CONTINUE;
  return (rb_gc_location(orig) != orig) ? ST_REPLACE : ST_CONTINUE;
}

static int compact_table_replace_i(st_data_t *key, st_data_t *val, st_data_t arg, int existing) {
  (void)key;
  (void)arg;
  (void)existing;
  *val = (st_data_t)rb_gc_location((VALUE)*val);
  return ST_CONTINUE;
}
#endif

static void curl_multi_mark(void *ptr) {
  ruby_curl_multi *rbcm = (ruby_curl_multi *)ptr;
  if (!rbcm) return;
  CURB_GC_MARK_MOVABLE(rbcm->perform_thread);
  CURB_GC_MARK_MOVABLE(rbcm->socket_poller_io);
  if (rbcm->attached) {
    st_foreach(rbcm->attached, mark_attached_i, (st_data_t)0);
  }
  if (rbcm->socket_io_cache) {
    st_foreach(rbcm->socket_io_cache, mark_attached_i, (st_data_t)0);
  }
}

#ifdef HAVE_RB_GC_LOCATION
static void curl_multi_compact(void *ptr) {
  ruby_curl_multi *rbcm = (ruby_curl_multi *)ptr;
  if (!rbcm) return;
  rbcm->perform_thread = CURB_GC_LOCATION(rbcm->perform_thread);
  rbcm->socket_poller_io = CURB_GC_LOCATION(rbcm->socket_poller_io);
#ifdef HAVE_RB_ST_FOREACH_WITH_REPLACE
  if (rbcm->attached) {
    st_foreach_with_replace(rbcm->attached, compact_table_check_i, compact_table_replace_i, (st_data_t)0);
  }
  if (rbcm->socket_io_cache) {
    st_foreach_with_replace(rbcm->socket_io_cache, compact_table_check_i, compact_table_replace_i, (st_data_t)0);
  }
#endif
}
#endif


/* =================== INIT LIB =====================*/
void init_curb_multi() {
#if !defined(_WIN32) && defined(HAVE_PTHREAD_ATFORK)
  pthread_atfork(NULL, NULL, curb_multi_atfork_child);
#endif
  idCall = rb_intern("call");
  idRequests = rb_intern("requests");
  idClosedP = rb_intern("closed?");
  idFlush = rb_intern("flush");
  idForFd = rb_intern("for_fd");
  idAutocloseEq = rb_intern("autoclose=");
  idAutoclose = rb_intern("_autoclose");
  idMessage = rb_intern("message");
  idBacktrace = rb_intern("backtrace");
  idSetBacktrace = rb_intern("set_backtrace");
  idRemoveIvar = rb_intern("remove_instance_variable");

  sym_complete_proc = ID2SYM(rb_intern("complete_proc"));
  sym_success_proc = ID2SYM(rb_intern("success_proc"));
  sym_failure_proc = ID2SYM(rb_intern("failure_proc"));
  sym_redirect_proc = ID2SYM(rb_intern("redirect_proc"));
  sym_missing_proc = ID2SYM(rb_intern("missing_proc"));
  sym_stderr_io = ID2SYM(rb_intern("stderr_io"));
  sym_autoclose = ID2SYM(rb_intern("autoclose"));

  str_mode_r = rb_obj_freeze(rb_str_new_cstr("r"));
  rb_global_variable(&str_mode_r);
  cRubyFiber = rb_const_get(rb_cObject, rb_intern("Fiber"));
  rb_global_variable(&cRubyFiber);
  cRubyRactor = Qnil;
  id_ractor_current = rb_intern("current");
  id_ractor_aref = rb_intern("[]");
  id_ractor_aset = rb_intern("[]=");
  id_ractor_default_timeout_key = rb_intern("__curb_multi_default_timeout");
  id_ractor_autoclose_key = rb_intern("__curb_multi_autoclose");
  if (rb_const_defined(rb_cObject, rb_intern("Ractor"))) {
    VALUE ractor = rb_const_get(rb_cObject, rb_intern("Ractor"));
    VALUE current = rb_funcall(ractor, id_ractor_current, 0);
    if (rb_respond_to(current, id_ractor_aref) && rb_respond_to(current, id_ractor_aset)) {
      cRubyRactor = ractor;
    }
  }
  rb_global_variable(&cRubyRactor);
  id_fiber_blocking_p = rb_intern("blocking?");
  id_fiber_scheduler = rb_intern("scheduler");
  id_kernel_sleep = rb_intern("kernel_sleep");
  id_io_wait = rb_intern("io_wait");
  id_deferred_exception_ivar = rb_intern("@__curb_deferred_exception");
  id_deferred_exception_source_id_ivar = rb_intern("@__curb_deferred_exception_source_id");
  id_requests_ivar = rb_intern("@requests");
  id_native_safety_signatures_ivar = rb_intern("@__curb_native_safety_signatures");
  cCurlMulti = rb_define_class_under(mCurl, "Multi", rb_cObject);

  rb_define_alloc_func(cCurlMulti, ruby_curl_multi_alloc);

  /* Class methods */
  rb_define_singleton_method(cCurlMulti, "default_timeout=", ruby_curl_multi_set_default_timeout, 1);
  rb_define_singleton_method(cCurlMulti, "default_timeout", ruby_curl_multi_get_default_timeout, 0);
  rb_define_singleton_method(cCurlMulti, "autoclose=", ruby_curl_multi_set_autoclose, 1);
  rb_define_singleton_method(cCurlMulti, "autoclose", ruby_curl_multi_get_autoclose, 0);
  /* Instance methods */
  rb_define_method(cCurlMulti, "initialize", ruby_curl_multi_initialize, 0);
  rb_define_method(cCurlMulti, "max_connects=", ruby_curl_multi_max_connects, 1);
  rb_define_method(cCurlMulti, "max_host_connections=", ruby_curl_multi_max_host_connections, 1);
  rb_define_method(cCurlMulti, "pipeline=", ruby_curl_multi_pipeline, 1);
  rb_define_method(cCurlMulti, "_add", ruby_curl_multi_add, 1);
  rb_define_method(cCurlMulti, "_remove", ruby_curl_multi_remove, 1);
  /*
   * perform uses the legacy fdset loop by default, but routes to the
   * socket-action drive loop when the calling fiber runs under a fiber
   * scheduler so sibling fibers keep running during transfers. The
   * socket-action path is also exposed directly as _socket_perform.
   */
  rb_define_method(cCurlMulti, "perform", ruby_curl_multi_perform, -1);
#if defined(HAVE_CURL_MULTI_SOCKET_ACTION) && defined(HAVE_CURLMOPT_SOCKETFUNCTION) && defined(HAVE_CURLMOPT_TIMERFUNCTION) && defined(HAVE_RB_THREAD_FD_SELECT) && !defined(_WIN32)
  rb_define_private_method(cCurlMulti, "_socket_perform", ruby_curl_multi_socket_perform, -1);
#endif
  rb_define_private_method(rb_singleton_class(cCurlMulti), "_socket_poller", ruby_curl_multi_socket_poller, 0);
  rb_define_method(cCurlMulti, "_close", ruby_curl_multi_close, 0);
  rb_define_private_method(cCurlMulti, "_mark_closed", ruby_curl_multi_mark_closed, 0);
}
