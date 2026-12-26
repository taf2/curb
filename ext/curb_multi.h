/* curb_multi.h - Curl easy mode
 * Copyright (c)2008 Todd A. Fisher.
 * Licensed under the Ruby License. See LICENSE for details.
 *
 * $Id$
 */
#ifndef __CURB_MULTI_H
#define __CURB_MULTI_H

#include "curb.h"
#include <curl/multi.h>
#ifndef _WIN32
#include <sys/types.h>
#endif

struct st_table;

#ifndef _WIN32
typedef struct {
  int fd;
  dev_t dev;
  ino_t ino;
} curb_tracked_socket;
#endif

typedef struct {
  int active;
  int running;
  int ruby_io_callbacks; /* Attached easies with any Ruby I/O callback armed. */
  char closed;
  char perform_active;
  VALUE perform_thread; /* Owner while a drive loop may release the GVL. */
  char callback_active;
  char allow_close_during_perform;
  CURLM *handle;
#ifndef _WIN32
  /* Fork tracking: a CURLM* created in a parent process must never be passed
   * to curl_multi_cleanup() in a forked child (doing so deadlocks libcurl 8.x's
   * Curl_thrdpool_destroy() and sends TLS close_notify on parent sockets).
   * Tracked sockets opened on this multi are closed directly via close(). */
  unsigned long fork_generation;
  pid_t owner_pid;
  curb_tracked_socket *tracked_sockets;
  size_t tracked_sockets_len;
  size_t tracked_sockets_cap;
#endif
  long max_connects;
  long max_host_connections;
  long pipeline;
  char max_connects_set;
  char max_host_connections_set;
  char pipeline_set;
  struct st_table *attached;
  struct st_table *socket_io_cache;
  VALUE socket_poller_io;
  /* Bumped on every add and stamped onto the easy (multi_attachment_generation),
   * so "attached after point X" is a comparison instead of a table snapshot.
   * Monotonic for the object's lifetime; never reset. */
  unsigned long attachment_sequence;
} ruby_curl_multi;

extern VALUE cCurlMulti;
extern const rb_data_type_t ruby_curl_multi_data_type;

void init_curb_multi();
int rb_curl_multi_easy_performing(void *rbce_ptr);
void rb_curl_multi_check_easy_thread(void *rbce_ptr);
void rb_curl_multi_remove_request_reference(VALUE self, VALUE easy);
void rb_curl_multi_forget_easy(ruby_curl_multi *rbcm, void *rbce_ptr);
CURLMcode rb_curl_multi_detach_easy(ruby_curl_multi *rbcm, void *rbce_ptr);
void rb_curl_multi_sync_easy_callbacks(ruby_curl_multi *rbcm, void *rbce_ptr);
int rb_curl_multi_same_process(void *rbcm_ptr);
void rb_curl_multi_abandon_inherited_ptr(void *ptr);
#ifndef _WIN32
void rb_curl_multi_track_socket(ruby_curl_multi *rbcm, int sockfd);
#endif


#endif
