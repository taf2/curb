/* curb_easy.h - Curl easy mode
 * Copyright (c)2006 Ross Bamford.
 * Licensed under the Ruby License. See LICENSE for details.
 *
 * $Id: curb_easy.h 25 2006-12-07 23:38:25Z roscopeco $
 */
#ifndef __CURB_EASY_H
#define __CURB_EASY_H

#include "curb.h"

#include <curl/easy.h>

#define CURB_NETWORK_POLICY_NONE 0
#define CURB_NETWORK_POLICY_PUBLIC 1

#define CURB_CIDR_FAMILY_IPV4 4
#define CURB_CIDR_FAMILY_IPV6 6

typedef struct {
  unsigned char family;
  unsigned char prefix_bits;
  unsigned char address[16];
} curb_cidr_rule;

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} curb_native_buf;

#ifdef CURL_VERSION_SSL
#if LIBCURL_VERSION_NUM >= 0x070b00
#  if LIBCURL_VERSION_NUM <= 0x071004
#    define CURB_FTPSSL         CURLOPT_FTP_SSL
#    define CURB_FTPSSL_ALL     CURLFTPSSL_ALL
#    define CURB_FTPSSL_TRY     CURLFTPSSL_TRY
#    define CURB_FTPSSL_CONTROL CURLFTPSSL_CONTROL
#    define CURB_FTPSSL_NONE    CURLFTPSSL_NONE
#  else
#    define CURB_FTPSSL         CURLOPT_USE_SSL
#    define CURB_FTPSSL_ALL     CURLUSESSL_ALL
#    define CURB_FTPSSL_TRY     CURLUSESSL_TRY
#    define CURB_FTPSSL_CONTROL CURLUSESSL_CONTROL
#    define CURB_FTPSSL_NONE    CURLUSESSL_NONE
#  endif
#endif
#endif

/* a lot of this *could* be kept in the handler itself,
 * but then we lose the ability to query it's status.
 */
typedef struct {
  /* The handler */
  CURL *curl;

  /* Buffer for error details from CURLOPT_ERRORBUFFER */
  char err_buf[CURL_ERROR_SIZE];
  char unsafe_destination_error[CURL_ERROR_SIZE];

  VALUE self; /* owning Ruby object */
  VALUE opts; /* rather then allocate everything we might need to store, allocate a Hash and only store objects we actually use... */
  VALUE multi; /* keep a multi handle alive for each easy handle not being used by a multi handle.  This improves easy performance when not within a multi context */
  VALUE callback_error; /* preserves body/header callback exceptions without mutating the Ruby object */
#ifndef HAVE_CURLOPT_COPYPOSTFIELDS
  VALUE borrowed_post_body; /* private, pinned storage for CURLOPT_POSTFIELDS, shared by duphandle */
#endif

  /* Other opts */
  unsigned short local_port;       // 0 is no port
  unsigned short local_port_range; // "  "  " "
  unsigned short proxy_port;       // "  "  " "
  int proxy_type;
  long http_auth_types;
  long proxy_auth_types;
  long max_redirs;
  char max_redirs_set; /* user configured max_redirs (nil = libcurl-style default) */
  char protocols_set; /* CURLOPT_PROTOCOLS(_STR) allowlist configured */
  unsigned long timeout;
  unsigned long timeout_ms;
  unsigned long connect_timeout;
  unsigned long connect_timeout_ms;
  long dns_cache_timeout;
  unsigned long ftp_response_timeout;
  long low_speed_limit;
  long low_speed_time;
  long max_send_speed_large;
  long max_recv_speed_large;
  long ssl_version;
  long ssl_verify_host;
  long use_ssl;
  long ftp_filemethod;
  long http_version;
  unsigned short resolve_mode;
  unsigned short network_policy;

  /* bool flags */
  char proxy_tunnel;
  char fetch_file_time;
  char ssl_verify_peer;
  char header_in_body;
  char use_netrc;
  char follow_location;
  char unrestricted_auth;
  char verbose;
  char multipart_form_post;
  char multipart_building; /* Disallow reentry while Ruby builds the form. */
  char multipart_form_active; /* Temporary CURLOPT_HTTPPOST owned by perform. */
  char enable_cookies;
  char cookielist_engine_enabled; /* track if CURLOPT_COOKIELIST was used with a non-command to enable engine */
  char ignore_content_length;
  char callback_active;
  char unsafe_destination_blocked;
  char allow_proxy;
  char allow_unix_socket;
  char forbid_reuse_set;
  char setup_active;
  char network_allowed_hosts_set;
  char network_allowed_cidr_rules_set;
  char body_buf_active;
  char header_buf_active;
  char body_materialized;
  char header_materialized;
  char body_ruby_fallback;
  char header_ruby_fallback;
  char body_limit_exceeded;
  char buf_oom;
  char has_ruby_io_callbacks;
  char multi_counted_ruby_io_callbacks;
  char inherited_multi_attached;
  unsigned int native_active;
  long forbid_reuse;

  curb_native_buf body_buf;
  curb_native_buf header_buf;
  size_t gc_accounted_bytes;

  struct curl_slist *curl_headers;
  struct curl_slist *curl_proxy_headers;
  struct curl_slist *curl_ftp_commands;
  struct curl_slist *curl_resolve;
  struct curl_slist *curl_connect_to;
  curb_cidr_rule *network_allowed_cidr_rules;
  char **network_allowed_hosts;
  /* C pointer to the ruby_curl_multi whose `attached` table currently holds
   * this easy handle (NULL when not attached). Safe to inspect during GC dfree
   * without dereferencing the Ruby VALUE `multi`. */
  void *attached_multi;

  /* CURLOPT_STDERR target. curb owns this FILE* (on a duplicated descriptor)
   * so closing or collecting the caller's IO cannot free it under libcurl. */
  FILE *stderr_file;

  /* attachment_sequence of the multi at the time this easy was last added. */
  unsigned long multi_attachment_generation;
  /* Monotonic counters for O(1) safe-mode cache and Multi signature validation. */
  unsigned long safety_mutation_seq;
  unsigned long safety_policy_version;
  curl_off_t downloaded_body_bytes;
  curl_off_t max_body_bytes;
  size_t network_allowed_cidr_rule_count;
  size_t network_allowed_host_count;
  int last_result; /* last result code from multi loop */

} ruby_curl_easy;

extern VALUE cCurlEasy;
extern const rb_data_type_t ruby_curl_easy_data_type;

ruby_curl_easy *ruby_curl_easy_get_handle(VALUE self);
void ruby_curl_easy_check_access(ruby_curl_easy *rbce);
VALUE curb_escape_string(CURL *curl, VALUE str, VALUE error_class, const char *error_message);

VALUE ruby_curl_easy_setup(ruby_curl_easy *rbce);
VALUE ruby_curl_easy_cleanup(VALUE self, ruby_curl_easy *rbce);
VALUE rb_curl_easy_take_callback_error(ruby_curl_easy *rbce);
void rb_curl_easy_finalize_native_buffers(ruby_curl_easy *rbce);
int rb_curl_easy_reclone_for_child(ruby_curl_easy *rbce, CURL **old_curl_out);

void init_curb_easy();

#endif
