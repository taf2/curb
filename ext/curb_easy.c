/* curb_easy.c - Curl easy mode
 * Copyright (c)2006 Ross Bamford.
 * Licensed under the Ruby License. See LICENSE for details.
 *
 * $Id: curb_easy.c 30 2006-12-09 12:30:24Z roscopeco $
 */
#include "curb_easy.h"
#include "curb_errors.h"
#include "curb_postfield.h"
#include "curb_upload.h"
#include "curb_multi.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <strings.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#if defined(HAVE_CURLOPT_OPENSOCKETFUNCTION) && defined(HAVE_CURLOPT_OPENSOCKETDATA)
#define CURB_HAVE_OPENSOCKET_NETWORK_POLICY 1
#endif

#if defined(HAVE_CURLOPT_PREREQFUNCTION) && defined(HAVE_CURLOPT_PREREQDATA)
#define CURB_HAVE_PREREQ_HOST_POLICY 1
#endif

extern VALUE mCurl;

static ID idCall;
static ID idJoin;
static ID idRead;
static ID idSeek;
static ID idToS;
static ID idToI;
static ID idPerform;
static ID idDup;
static ID idStat;
static ID idSize;
static VALUE rbstrAmp;
static ID idNetworkPolicyNone;
static ID idNetworkPolicyPublic;

/* Pre-interned option hash keys (Symbols) for hot paths */
static VALUE sym_url;
static VALUE sym_doh_url;
static VALUE sym_dns_servers;
static VALUE sym_allowed_hosts;
static VALUE sym_allowed_cidrs;
static VALUE sym_interface_hm;
static VALUE sym_username;
static VALUE sym_password;
static VALUE sym_userpwd;
static VALUE sym_proxy_url;
static VALUE sym_proxypwd;
static VALUE sym_noproxy;
static VALUE sym_body_proc;
static VALUE sym_body_data;
static VALUE sym_header_proc;
static VALUE sym_header_data;
static VALUE sym_encoding;
static VALUE sym_progress_proc;
static VALUE sym_debug_proc;
static VALUE sym_upload;
static VALUE sym_cookiejar;
static VALUE sym_cookiefile;
static VALUE sym_cookies;
static VALUE sym_cert;
static VALUE sym_certtype;
static VALUE sym_certpassword;
static VALUE sym_cert_key;
static VALUE sym_cacert;
static VALUE sym_useragent;
static VALUE sym_headers;
static VALUE sym_proxy_headers;
static VALUE sym_ftp_commands;
static VALUE sym_resolve;
static VALUE sym_connect_to;
static VALUE sym_postdata_buffer;
static VALUE sym_stderr_io;

/* Frozen header name keys reused in put_data= */
static VALUE str_content_length;
static VALUE str_expect;
static VALUE str_transfer_encoding;

#ifdef RDOC_NEVER_DEFINED
  mCurl = rb_define_module("Curl");
#endif

VALUE cCurlEasy;

// for Ruby 1.8
#ifndef HAVE_RB_IO_STDIO_FILE
static FILE * rb_io_stdio_file(rb_io_t *fptr) {
  return fptr->f;
}
#endif
static struct curl_slist *duplicate_curl_slist(struct curl_slist *list);
static size_t proc_data_handler(char *stream, size_t size, size_t nmemb, VALUE proc);
static int curb_array_includes_string(VALUE list, VALUE value);

static void curb_easy_apply_thread_defaults(ruby_curl_easy *rbce) {
#ifdef HAVE_CURLOPT_NOSIGNAL
  CURLcode ecode = curl_easy_setopt(rbce->curl, CURLOPT_NOSIGNAL, 1L);
  if (ecode != CURLE_OK) {
    raise_curl_easy_error_exception(ecode);
  }
#else
  (void)rbce;
#endif
}

/* ================== CURL HANDLER FUNCS ==============*/

static int curb_ipv4_is_unsafe_destination(const unsigned char *ip) {
  if (ip[0] == 0) return 1;                                /* 0.0.0.0/8 */
  if (ip[0] == 10) return 1;                               /* RFC1918 */
  if (ip[0] == 100 && (ip[1] & 0xc0) == 0x40) return 1;    /* 100.64.0.0/10 */
  if (ip[0] == 100 && ip[1] == 100 && ip[2] == 100 && ip[3] == 200) return 1;
  if (ip[0] == 127) return 1;                              /* loopback */
  if (ip[0] == 169 && ip[1] == 254) return 1;              /* link-local / metadata */
  if (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) return 1;/* RFC1918 */
  if (ip[0] == 192 && ip[1] == 168) return 1;              /* RFC1918 */
  if (ip[0] == 192 && ip[1] == 0 && ip[2] == 0) return 1;  /* IETF protocol assignments */
  if (ip[0] == 192 && ip[1] == 0 && ip[2] == 2) return 1;  /* TEST-NET-1 */
  if (ip[0] == 198 && (ip[1] == 18 || ip[1] == 19)) return 1;
  if (ip[0] == 198 && ip[1] == 51 && ip[2] == 100) return 1;
  if (ip[0] == 203 && ip[1] == 0 && ip[2] == 113) return 1;
  if (ip[0] >= 224) return 1;                              /* multicast/reserved */

  return 0;
}

static int curb_ip_prefix_matches(const unsigned char *ip, const unsigned char *prefix, int bits) {
  int full_bytes = bits / 8;
  int remaining_bits = bits % 8;
  int i;

  for (i = 0; i < full_bytes; i++) {
    if (ip[i] != prefix[i]) return 0;
  }

  if (remaining_bits) {
    unsigned char mask = (unsigned char)(0xff << (8 - remaining_bits));
    if ((ip[full_bytes] & mask) != (prefix[full_bytes] & mask)) return 0;
  }

  return 1;
}

static int curb_ipv6_prefix_matches(const unsigned char *ip, const unsigned char *prefix, int bits) {
  return curb_ip_prefix_matches(ip, prefix, bits);
}

static int curb_ipv6_is_all_zero(const unsigned char *ip) {
  int i;

  for (i = 0; i < 16; i++) {
    if (ip[i] != 0) return 0;
  }

  return 1;
}

static int curb_ipv6_is_ipv4_mapped(const unsigned char *ip) {
  static const unsigned char prefix[12] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff
  };

  return curb_ipv6_prefix_matches(ip, prefix, 96);
}

static int curb_ipv6_is_ipv4_compatible(const unsigned char *ip) {
  static const unsigned char prefix[12] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
  };

  return curb_ipv6_prefix_matches(ip, prefix, 96);
}

static int curb_ipv6_is_nat64_well_known(const unsigned char *ip) {
  static const unsigned char prefix[12] = {
    0x00, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0
  };

  return curb_ipv6_prefix_matches(ip, prefix, 96);
}

static int curb_ipv6_is_nat64_local_use(const unsigned char *ip) {
  static const unsigned char prefix[6] = {
    0x00, 0x64, 0xff, 0x9b, 0x00, 0x01
  };

  return curb_ipv6_prefix_matches(ip, prefix, 48);
}

static int curb_ipv6_is_unsafe_destination(const unsigned char *ip) {
  static const unsigned char documentation_prefix[4] = { 0x20, 0x01, 0x0d, 0xb8 };
  static const unsigned char benchmarking_prefix[6] = { 0x20, 0x01, 0x00, 0x02, 0, 0 };

  if (curb_ipv6_is_all_zero(ip)) return 1;                 /* ::/128 */
  if (curb_ipv6_is_ipv4_mapped(ip)) return curb_ipv4_is_unsafe_destination(ip + 12);
  if (curb_ipv6_is_nat64_well_known(ip)) return curb_ipv4_is_unsafe_destination(ip + 12);
  if (curb_ipv6_is_nat64_local_use(ip)) return 1;
  if (curb_ipv6_is_ipv4_compatible(ip)) return 1;          /* deprecated non-public space */
  if (ip[0] == 0 && ip[1] == 0 && ip[14] == 0 && ip[15] == 1) return 1;
  if ((ip[0] & 0xfe) == 0xfc) return 1;                    /* fc00::/7 */
  if (ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80) return 1;   /* fe80::/10 */
  if (ip[0] == 0xfe && (ip[1] & 0xc0) == 0xc0) return 1;   /* fec0::/10 */
  if (ip[0] == 0xff) return 1;                             /* multicast */
  if (curb_ipv6_prefix_matches(ip, documentation_prefix, 32)) return 1;
  if (curb_ipv6_prefix_matches(ip, benchmarking_prefix, 48)) return 1;
  if (ip[0] == 0x20 && ip[1] == 0x02) return 1;            /* 2002::/16 */

  return 0;
}

static void curb_clear_network_allowed_cidr_rules(ruby_curl_easy *rbce) {
  if (!rbce) return;

  rbce->network_allowed_cidr_rules_set = 0;
  if (!rbce->network_allowed_cidr_rules) return;

  xfree(rbce->network_allowed_cidr_rules);
  rbce->network_allowed_cidr_rules = NULL;
  rbce->network_allowed_cidr_rule_count = 0;
}

static void curb_raise_invalid_cidr(char *tmp, const char *cidr) {
  if (tmp) xfree(tmp);
  rb_raise(rb_eArgError, "invalid CIDR range: %s", cidr);
}

static void curb_parse_cidr_rule(const char *cidr, curb_cidr_rule *rule) {
  size_t len;
  char *tmp;
  char *address;
  char *prefix_str = NULL;
  char *slash;
  long prefix = -1;
  int max_prefix = 0;
  unsigned char parsed[16];

  if (!cidr || !rule) {
    rb_raise(rb_eArgError, "invalid CIDR range");
  }

  len = strlen(cidr);
  if (len == 0) {
    rb_raise(rb_eArgError, "invalid CIDR range: %s", cidr);
  }

  tmp = ALLOC_N(char, len + 1);
  memcpy(tmp, cidr, len + 1);
  address = tmp;

  if (address[0] == '[') {
    char *closing = strchr(address, ']');
    if (!closing) curb_raise_invalid_cidr(tmp, cidr);

    *closing = '\0';
    address++;

    if (closing[1] == '/') {
      prefix_str = closing + 2;
    } else if (closing[1] != '\0') {
      curb_raise_invalid_cidr(tmp, cidr);
    }
  } else {
    slash = strchr(address, '/');
    if (slash) {
      *slash = '\0';
      prefix_str = slash + 1;
    }
  }

  memset(rule, 0, sizeof(curb_cidr_rule));

  if (inet_pton(AF_INET, address, parsed) == 1) {
    rule->family = CURB_CIDR_FAMILY_IPV4;
    max_prefix = 32;
    memcpy(rule->address, parsed, 4);
  } else if (inet_pton(AF_INET6, address, parsed) == 1) {
    rule->family = CURB_CIDR_FAMILY_IPV6;
    max_prefix = 128;
    memcpy(rule->address, parsed, 16);
  } else {
    curb_raise_invalid_cidr(tmp, cidr);
  }

  if (prefix_str) {
    char *endptr = NULL;

    if (prefix_str[0] == '\0') curb_raise_invalid_cidr(tmp, cidr);

    errno = 0;
    prefix = strtol(prefix_str, &endptr, 10);
    if (errno != 0 || !endptr || *endptr != '\0' || prefix < 0 || prefix > max_prefix) {
      curb_raise_invalid_cidr(tmp, cidr);
    }
  } else {
    prefix = max_prefix;
  }

  rule->prefix_bits = (unsigned char)prefix;
  xfree(tmp);
}

static VALUE curb_normalize_cidr_list(VALUE cidrs) {
  VALUE list;
  VALUE normalized;
  VALUE seen = Qnil;
  long i, len;

  if (NIL_P(cidrs)) return Qnil;

  list = rb_check_array_type(cidrs);
  if (NIL_P(list)) {
    list = rb_ary_new_from_args(1, cidrs);
  }

  len = RARRAY_LEN(list);
  normalized = rb_ary_new_capa(len);
  if (len > 8) {
    seen = rb_hash_new();
  }
  for (i = 0; i < len; i++) {
    VALUE item = rb_ary_entry(list, i);
    VALUE cidr = rb_obj_as_string(item);
    curb_cidr_rule unused_rule;

    curb_parse_cidr_rule(StringValueCStr(cidr), &unused_rule);
    if (!NIL_P(seen)) {
      if (NIL_P(rb_hash_aref(seen, cidr))) {
        VALUE dup = rb_str_dup(cidr);
        rb_hash_aset(seen, dup, Qtrue);
        rb_ary_push(normalized, dup);
      }
    } else if (!curb_array_includes_string(normalized, cidr)) {
      rb_ary_push(normalized, rb_str_dup(cidr));
    }
  }
  RB_GC_GUARD(seen);

  return normalized;
}

static VALUE curb_dup_string_array(VALUE list) {
  VALUE copy;
  long i;

  if (NIL_P(list)) return Qnil;

  copy = rb_ary_new_capa(RARRAY_LEN(list));
  for (i = 0; i < RARRAY_LEN(list); i++) {
    rb_ary_push(copy, rb_str_dup(rb_ary_entry(list, i)));
  }

  return copy;
}

static int curb_array_includes_string(VALUE list, VALUE value) {
  long i;

  for (i = 0; i < RARRAY_LEN(list); i++) {
    if (rb_str_cmp(rb_ary_entry(list, i), value) == 0) return 1;
  }

  return 0;
}

static char curb_ascii_downcase(char c) {
  if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
  return c;
}

static char *curb_normalized_host_from_range(const char *start, const char *end, int raise_errors) {
  char *host;
  size_t len;
  size_t i;

  while (start < end && (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')) start++;
  while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) end--;
  while (end > start && end[-1] == '.') end--;

  if (end <= start) {
    if (!raise_errors) return NULL;
    rb_raise(rb_eArgError, "allowed_hosts cannot include blank entries");
  }

  len = (size_t)(end - start);
  if (raise_errors) {
    host = ALLOC_N(char, len + 1);
  } else {
    /* Called from libcurl's CURLOPT_PREREQFUNCTION callback: use plain C
     * malloc so we never trigger Ruby GC or NoMemoryError longjmp inside libcurl. */
    host = (char *)malloc(len + 1);
    if (!host) return NULL;
  }
  for (i = 0; i < len; i++) {
    host[i] = curb_ascii_downcase(start[i]);
  }
  host[len] = '\0';

  return host;
}

static char *curb_normalize_host_value_impl(const char *value, int raise_errors) {
  const char *start;
  const char *end;
  const char *scheme;
  const char *authority_end;
  const char *scan;
  const char *last_at = NULL;
  int colon_count = 0;

  if (!value) {
    if (!raise_errors) return NULL;
    rb_raise(rb_eArgError, "allowed_hosts cannot include blank entries");
  }

  start = value;
  end = value + strlen(value);
  while (start < end && (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')) start++;
  while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) end--;
  if (end <= start) {
    if (!raise_errors) return NULL;
    rb_raise(rb_eArgError, "allowed_hosts cannot include blank entries");
  }

  scheme = strstr(start, "://");
  if (scheme && scheme < end) {
    start = scheme + 3;
  }

  authority_end = end;
  for (scan = start; scan < end; scan++) {
    if (*scan == '/' || *scan == '?' || *scan == '#') {
      authority_end = scan;
      break;
    }
  }

  for (scan = start; scan < authority_end; scan++) {
    if (*scan == '@') last_at = scan;
  }
  if (last_at) start = last_at + 1;

  if (start < authority_end && *start == '[') {
    const char *closing = start + 1;
    while (closing < authority_end && *closing != ']') closing++;
    if (closing >= authority_end) {
      if (!raise_errors) return NULL;
      rb_raise(rb_eArgError, "invalid allowed host: %s", value);
    }
    return curb_normalized_host_from_range(start + 1, closing, raise_errors);
  }

  for (scan = start; scan < authority_end; scan++) {
    if (*scan == ':' && ++colon_count == 2) break;
  }

  if (colon_count <= 1) {
    for (scan = start; scan < authority_end; scan++) {
      if (*scan == ':') {
        authority_end = scan;
        break;
      }
    }
  }

  return curb_normalized_host_from_range(start, authority_end, raise_errors);
}

static char *curb_normalize_host_value(const char *value) {
  return curb_normalize_host_value_impl(value, 1);
}

static char *curb_try_normalize_host_value(const char *value) {
  return curb_normalize_host_value_impl(value, 0);
}

static VALUE curb_normalize_host_list(VALUE hosts) {
  VALUE list;
  VALUE normalized;
  VALUE seen = Qnil;
  long i, len;

  if (NIL_P(hosts)) return Qnil;

  list = rb_check_array_type(hosts);
  if (NIL_P(list)) {
    list = rb_ary_new_from_args(1, hosts);
  }

  len = RARRAY_LEN(list);
  normalized = rb_ary_new_capa(len);
  if (len > 8) {
    seen = rb_hash_new();
  }
  for (i = 0; i < len; i++) {
    VALUE item = rb_ary_entry(list, i);
    VALUE host_value = rb_obj_as_string(item);
    char *host = curb_normalize_host_value(StringValueCStr(host_value));
    RB_GC_GUARD(host_value);
    VALUE normalized_host = rb_str_new_cstr(host);
    xfree(host);

    if (!NIL_P(seen)) {
      if (NIL_P(rb_hash_aref(seen, normalized_host))) {
        rb_hash_aset(seen, normalized_host, Qtrue);
        rb_ary_push(normalized, normalized_host);
      }
    } else if (!curb_array_includes_string(normalized, normalized_host)) {
      rb_ary_push(normalized, normalized_host);
    }
  }
  RB_GC_GUARD(seen);

  return normalized;
}

static void curb_clear_network_allowed_hosts(ruby_curl_easy *rbce) {
  size_t i;

  if (!rbce) return;

  rbce->network_allowed_hosts_set = 0;
  if (!rbce->network_allowed_hosts) return;

  for (i = 0; i < rbce->network_allowed_host_count; i++) {
    if (rbce->network_allowed_hosts[i]) xfree(rbce->network_allowed_hosts[i]);
  }
  xfree(rbce->network_allowed_hosts);
  rbce->network_allowed_hosts = NULL;
  rbce->network_allowed_host_count = 0;
}

static char *curb_strdup_cstr(const char *value) {
  size_t len = strlen(value);
  char *copy = ALLOC_N(char, len + 1);
  memcpy(copy, value, len + 1);
  return copy;
}

static void curb_prepare_network_allowed_hosts(ruby_curl_easy *rbce) {
  VALUE hosts;
  long count;
  long i;
  char **rules;

  if (!rbce) return;

  curb_clear_network_allowed_hosts(rbce);

  hosts = rb_hash_aref(rbce->opts, sym_allowed_hosts);
  if (NIL_P(hosts)) return;

  rbce->network_allowed_hosts_set = 1;
  count = RARRAY_LEN(hosts);
  if (count <= 0) return;

  rules = ALLOC_N(char *, count);
  for (i = 0; i < count; i++) {
    VALUE host = rb_ary_entry(hosts, i);
    rules[i] = curb_strdup_cstr(StringValueCStr(host));
    RB_GC_GUARD(host);
  }

  rbce->network_allowed_hosts = rules;
  rbce->network_allowed_host_count = (size_t)count;
}

static int curb_host_rules_match(const ruby_curl_easy *rbce, const char *host) {
  size_t i;

  if (!rbce || !rbce->network_allowed_hosts_set) return 1;

  for (i = 0; i < rbce->network_allowed_host_count; i++) {
    if (strcmp(host, rbce->network_allowed_hosts[i]) == 0) return 1;
  }

  return 0;
}

static void curb_prepare_network_allowed_cidr_rules(ruby_curl_easy *rbce) {
  VALUE cidrs;
  long count;
  long i;
  curb_cidr_rule *rules;

  if (!rbce) return;

  curb_clear_network_allowed_cidr_rules(rbce);

  cidrs = rb_hash_aref(rbce->opts, sym_allowed_cidrs);
  if (NIL_P(cidrs)) return;

  rbce->network_allowed_cidr_rules_set = 1;
  count = RARRAY_LEN(cidrs);
  if (count <= 0) return;

  rules = ALLOC_N(curb_cidr_rule, count);
  for (i = 0; i < count; i++) {
    VALUE cidr = rb_ary_entry(cidrs, i);
    curb_parse_cidr_rule(StringValueCStr(cidr), &rules[i]);
    RB_GC_GUARD(cidr);
  }

  rbce->network_allowed_cidr_rules = rules;
  rbce->network_allowed_cidr_rule_count = (size_t)count;
}

static int curb_cidr_rules_match(const ruby_curl_easy *rbce, unsigned char family, const unsigned char *ip) {
  size_t i;

  if (!rbce || !rbce->network_allowed_cidr_rules_set) return 1;

  for (i = 0; i < rbce->network_allowed_cidr_rule_count; i++) {
    const curb_cidr_rule *rule = &rbce->network_allowed_cidr_rules[i];
    if (rule->family != family) continue;
    if (curb_ip_prefix_matches(ip, rule->address, rule->prefix_bits)) return 1;
  }

  return 0;
}

static void curb_format_ipv4(char *buf, size_t len, const unsigned char *ip) {
  snprintf(buf, len, "%u.%u.%u.%u",
           (unsigned int)ip[0], (unsigned int)ip[1],
           (unsigned int)ip[2], (unsigned int)ip[3]);
}

static void curb_format_ipv6(char *buf, size_t len, const unsigned char *ip) {
#ifdef AF_INET6
#ifdef _WIN32
  if (inet_ntop(AF_INET6, (void *)ip, buf, len)) return;
#else
  if (inet_ntop(AF_INET6, (const void *)ip, buf, (socklen_t)len)) return;
#endif
#endif

  snprintf(buf, len,
           "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
           (unsigned int)ip[0], (unsigned int)ip[1],
           (unsigned int)ip[2], (unsigned int)ip[3],
           (unsigned int)ip[4], (unsigned int)ip[5],
           (unsigned int)ip[6], (unsigned int)ip[7],
           (unsigned int)ip[8], (unsigned int)ip[9],
           (unsigned int)ip[10], (unsigned int)ip[11],
           (unsigned int)ip[12], (unsigned int)ip[13],
           (unsigned int)ip[14], (unsigned int)ip[15]);
}

static void curb_store_destination_error(ruby_curl_easy *rbce, const char *address, const char *reason) {
  if (!rbce) return;

  rbce->unsafe_destination_blocked = 1;

  if (reason && reason[0]) {
    snprintf(rbce->unsafe_destination_error, CURL_ERROR_SIZE,
             "blocked destination address %s %s by public network policy", address, reason);
  } else {
    snprintf(rbce->unsafe_destination_error, CURL_ERROR_SIZE,
             "blocked unsafe destination address %s by public network policy", address);
  }

  snprintf(rbce->err_buf, CURL_ERROR_SIZE, "%s", rbce->unsafe_destination_error);
}

static void curb_store_unsafe_destination_error(ruby_curl_easy *rbce, const char *address) {
  curb_store_destination_error(rbce, address, NULL);
}

static void curb_store_host_allowlist_error(ruby_curl_easy *rbce, const char *host) {
  if (!rbce) return;

  rbce->unsafe_destination_blocked = 1;
  snprintf(rbce->unsafe_destination_error, CURL_ERROR_SIZE,
           "blocked URL host %s by safe mode host allowlist", host ? host : "unknown");
  snprintf(rbce->err_buf, CURL_ERROR_SIZE, "%s", rbce->unsafe_destination_error);
}

#ifdef CURB_HAVE_PREREQ_HOST_POLICY
static int curb_host_allowlist_prereq(void *clientp,
                                      char *conn_primary_ip,
                                      char *conn_local_ip,
                                      int conn_primary_port,
                                      int conn_local_port) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)clientp;
  char *effective_url = NULL;
  char *host = NULL;
  CURLcode rc;

  (void)conn_primary_ip;
  (void)conn_local_ip;
  (void)conn_primary_port;
  (void)conn_local_port;

  if (!rbce || !rbce->network_allowed_hosts_set) {
    return CURL_PREREQFUNC_OK;
  }

  rc = curl_easy_getinfo(rbce->curl, CURLINFO_EFFECTIVE_URL, &effective_url);
  if (rc != CURLE_OK || !effective_url) {
    curb_store_host_allowlist_error(rbce, "unknown");
    return CURL_PREREQFUNC_ABORT;
  }

  host = curb_try_normalize_host_value(effective_url);
  if (!host) {
    curb_store_host_allowlist_error(rbce, "unknown");
    return CURL_PREREQFUNC_ABORT;
  }

  if (!curb_host_rules_match(rbce, host)) {
    curb_store_host_allowlist_error(rbce, host);
    free(host);
    return CURL_PREREQFUNC_ABORT;
  }

  free(host);
  return CURL_PREREQFUNC_OK;
}
#endif

#if defined(CURB_HAVE_OPENSOCKET_NETWORK_POLICY) && defined(HAVE_CURLOPT_DOH_URL)
/* libcurl's DoH probe transfers do not inherit the socket policy callback,
 * so under :public the DoH endpoint must be vetted before the transfer.
 * Only public IP literals are accepted: a hostname would be resolved outside
 * the policy, leaving a DNS-rebinding window. The host is taken from
 * libcurl's own URL parser so it matches what libcurl will connect to. */
static void curb_check_public_doh_url(ruby_curl_easy *rbce, const char *doh_url) {
  CURLU *parsed_url;
  char *host = NULL;
  char literal[INET6_ADDRSTRLEN + 3];
  char *address = literal;
  size_t len;
  unsigned char ip[16];
  int parsed = 0;

  parsed_url = curl_url();
  if (!parsed_url) {
    rb_raise(rb_eNoMemError, "Failed to allocate URL parser for DoH URL check");
  }
  if (curl_url_set(parsed_url, CURLUPART_URL, doh_url, 0) == CURLUE_OK &&
      curl_url_get(parsed_url, CURLUPART_HOST, &host, 0) == CURLUE_OK && host) {
    len = strlen(host);
    if (len < sizeof(literal)) {
      memcpy(literal, host, len + 1);
      parsed = 1;
    }
  }
  if (host) curl_free(host);
  curl_url_cleanup(parsed_url);

  if (!parsed) {
    rb_raise(eCurlErrUnsafeDestination,
             "DoH URL must use a public IP address under public network policy");
  }

  len = strlen(address);
  if (len >= 2 && address[0] == '[' && address[len - 1] == ']') {
    address[len - 1] = '\0';
    address++;
  }

  if (inet_pton(AF_INET, address, ip) == 1) {
    if (curb_ipv4_is_unsafe_destination(ip) || !curb_cidr_rules_match(rbce, CURB_CIDR_FAMILY_IPV4, ip)) {
      rb_raise(eCurlErrUnsafeDestination,
               "DoH URL address %s is not allowed by public network policy", address);
    }
  } else if (inet_pton(AF_INET6, address, ip) == 1) {
    if (curb_ipv6_is_unsafe_destination(ip) || !curb_cidr_rules_match(rbce, CURB_CIDR_FAMILY_IPV6, ip)) {
      rb_raise(eCurlErrUnsafeDestination,
               "DoH URL address %s is not allowed by public network policy", address);
    }
  } else {
    rb_raise(eCurlErrUnsafeDestination,
             "DoH URL must use a public IP address under public network policy (got host %s)", address);
  }
}
#endif

#ifdef CURB_HAVE_OPENSOCKET_NETWORK_POLICY
/* file:// opens no socket, so the public policy's socket check never sees
 * it. Without a protocol allowlist, reject it up front; libcurl's default
 * redirect protocols already exclude file. The scheme comes from libcurl's
 * parser when available. */
static void curb_check_public_url_scheme(const char *url) {
  int is_file = 0;
#if LIBCURL_VERSION_NUM >= 0x073e00
  CURLU *parsed_url = curl_url();
  char *scheme = NULL;
  if (!parsed_url) {
    rb_raise(rb_eNoMemError, "Failed to allocate URL parser for scheme check");
  }
  if (curl_url_set(parsed_url, CURLUPART_URL, url, CURLU_GUESS_SCHEME | CURLU_NON_SUPPORT_SCHEME) == CURLUE_OK &&
      curl_url_get(parsed_url, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK && scheme) {
    is_file = STRCASECMP(scheme, "file") == 0;
  }
  if (scheme) curl_free(scheme);
  curl_url_cleanup(parsed_url);
#else
  while (*url == ' ' || *url == '\t') url++;
  is_file = STRNCASECMP(url, "file:", 5) == 0;
#endif
  if (is_file) {
    rb_raise(eCurlErrUnsafeDestination, "file:// URLs are not allowed by public network policy");
  }
}
#endif

#ifdef CURB_HAVE_OPENSOCKET_NETWORK_POLICY
static curl_socket_t curb_public_network_opensocket(void *clientp, curlsocktype purpose, struct curl_sockaddr *address) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)clientp;
  curl_socket_t sockfd;
  char address_string[80];
  int checked_destination_address = 0;

  (void)purpose;

  if (!address) {
    curb_store_unsafe_destination_error(rbce, "unknown");
    return CURL_SOCKET_BAD;
  }

#ifdef AF_INET
  if (address->family == AF_INET && address->addrlen >= sizeof(struct sockaddr_in)) {
    const struct sockaddr_in *sin = (const struct sockaddr_in *)&address->addr;
    const unsigned char *ip = (const unsigned char *)&sin->sin_addr;
    checked_destination_address = 1;

    if (curb_ipv4_is_unsafe_destination(ip)) {
      curb_format_ipv4(address_string, sizeof(address_string), ip);
      curb_store_unsafe_destination_error(rbce, address_string);
      return CURL_SOCKET_BAD;
    }

    if (!curb_cidr_rules_match(rbce, CURB_CIDR_FAMILY_IPV4, ip)) {
      curb_format_ipv4(address_string, sizeof(address_string), ip);
      curb_store_destination_error(rbce, address_string, "outside allowed CIDR ranges");
      return CURL_SOCKET_BAD;
    }
  }
#endif

#ifdef AF_INET6
  if (address->family == AF_INET6 && address->addrlen >= sizeof(struct sockaddr_in6)) {
    const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)&address->addr;
    const unsigned char *ip = (const unsigned char *)&sin6->sin6_addr;
    checked_destination_address = 1;

    if (curb_ipv6_is_unsafe_destination(ip)) {
      curb_format_ipv6(address_string, sizeof(address_string), ip);
      curb_store_unsafe_destination_error(rbce, address_string);
      return CURL_SOCKET_BAD;
    }

    if (!curb_cidr_rules_match(rbce, CURB_CIDR_FAMILY_IPV6, ip)) {
      curb_format_ipv6(address_string, sizeof(address_string), ip);
      curb_store_destination_error(rbce, address_string, "outside allowed CIDR ranges");
      return CURL_SOCKET_BAD;
    }
  }
#endif

  /* Anything other than an IP socket (e.g. a Unix domain socket configured
   * after the policy was applied) has no address to vet. Refuse it unless
   * Unix sockets were explicitly allowed. */
  if (!checked_destination_address && rbce && !rbce->allow_unix_socket) {
    curb_store_destination_error(rbce, "(non-IP socket)", "is not allowed");
    return CURL_SOCKET_BAD;
  }

  if (!checked_destination_address && rbce && rbce->network_allowed_cidr_rules_set) {
    curb_store_destination_error(rbce, "unknown", "outside allowed CIDR ranges");
    return CURL_SOCKET_BAD;
  }

  sockfd = socket(address->family, address->socktype, address->protocol);
  if (sockfd == CURL_SOCKET_BAD) {
    return CURL_SOCKET_BAD;
  }

  return sockfd;
}

/* Unified opensocket callback: enforces the public network policy when enabled
 * and records every socket opened on the owning Curl::Multi (on POSIX) so a
 * forked child can safely release inherited descriptors without sending TLS
 * close_notify or protocol teardown frames over the parent's live sockets. */
static curl_socket_t curb_opensocket_callback(void *clientp,
                                              curlsocktype purpose,
                                              struct curl_sockaddr *address) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)clientp;
  curl_socket_t sockfd;

  if (rbce && rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC) {
    sockfd = curb_public_network_opensocket(clientp, purpose, address);
  } else {
    if (!address) {
      return CURL_SOCKET_BAD;
    }
#if !defined(_WIN32) && defined(SOCK_CLOEXEC)
    sockfd = socket(address->family, address->socktype | SOCK_CLOEXEC, address->protocol);
    if (sockfd == CURL_SOCKET_BAD && errno == EINVAL) {
      sockfd = socket(address->family, address->socktype, address->protocol);
    }
#else
    sockfd = socket(address->family, address->socktype, address->protocol);
#endif
  }

#ifndef _WIN32
  if (sockfd != CURL_SOCKET_BAD) {
#if !defined(SOCK_CLOEXEC) && defined(FD_CLOEXEC)
    int flags = fcntl((int)sockfd, F_GETFD, 0);
    if (flags >= 0) {
      fcntl((int)sockfd, F_SETFD, flags | FD_CLOEXEC);
    }
#endif
    if (rbce && rbce->attached_multi) {
      rb_curl_multi_track_socket((ruby_curl_multi *)rbce->attached_multi, (int)sockfd);
    }
  }
#endif

  return sockfd;
}
#endif

static VALUE make_aborted_jump_exception(VALUE unused) {
  (void)unused;
  return rb_exc_new_cstr(eCurlErrAbortedByCallback, "aborted by non-local jump in callback");
}

static int curb_value_is_exception(VALUE obj) {
  /* rb_protect can leave an internal T_IMEMO (e.g. imemo_throw_data) in
   * rb_errinfo() for non-exception jumps (throw/break/return). Calling
   * rb_obj_is_kind_of on a T_IMEMO crashes because it has no klass pointer. */
  return !NIL_P(obj) && !SPECIAL_CONST_P(obj) && BUILTIN_TYPE(obj) == T_OBJECT &&
         rb_obj_is_kind_of(obj, rb_eException);
}

static void store_protected_callback_error(ruby_curl_easy *rbce, int store_standard_errors) {
  VALUE err = rb_errinfo();
  rb_set_errinfo(Qnil);
  if (!rbce || !NIL_P(rbce->callback_error)) {
    return;
  }
  if (curb_value_is_exception(err)) {
    if (store_standard_errors || !rb_obj_is_kind_of(err, rb_eStandardError)) {
      CURB_OBJ_WRITE(rbce->self, &rbce->callback_error, err);
    }
  } else if (store_standard_errors) {
    int state = 0;
    VALUE exc = rb_protect(make_aborted_jump_exception, Qnil, &state);
    if (state == 0) {
      CURB_OBJ_WRITE(rbce->self, &rbce->callback_error, exc);
    } else {
      rb_set_errinfo(Qnil);
    }
  }
}

static void curb_native_buf_free(curb_native_buf *buf) {
  if (buf && buf->data) {
    free(buf->data);
    buf->data = NULL;
  }
  if (buf) {
    buf->len = 0;
    buf->cap = 0;
  }
}

/* Report native response buffer memory changes to Ruby's GC so discarded
 * Curl::Easy handles with unread bodies trigger collection. Must only be
 * called with the GVL held (never from GVL-free write callbacks). */
static void curb_easy_sync_gc_memory(ruby_curl_easy *rbce) {
#ifdef HAVE_RB_GC_ADJUST_MEMORY_USAGE
  size_t current;
  ssize_t delta;

  if (!rbce) {
    return;
  }
  current = rbce->body_buf.cap + rbce->header_buf.cap;
  if (current == rbce->gc_accounted_bytes) {
    return;
  }
  if (current > rbce->gc_accounted_bytes) {
    size_t diff = current - rbce->gc_accounted_bytes;
    delta = diff > (size_t)SSIZE_MAX ? SSIZE_MAX : (ssize_t)diff;
  } else {
    size_t diff = rbce->gc_accounted_bytes - current;
    delta = diff > (size_t)SSIZE_MAX ? -SSIZE_MAX : -(ssize_t)diff;
  }
  rbce->gc_accounted_bytes = current;
  rb_gc_adjust_memory_usage(delta);
#else
  (void)rbce;
#endif
}

void rb_curl_easy_finalize_native_buffers(ruby_curl_easy *rbce) {
  if (!rbce) {
    return;
  }

  if (rbce->buf_oom) {
    rbce->buf_oom = 0;
    if (NIL_P(rbce->callback_error)) {
      VALUE exc = rb_exc_new_cstr(rb_eNoMemError, "Failed to allocate response buffer");
      CURB_OBJ_WRITE(rbce->self, &rbce->callback_error, exc);
    }
  } else if (rbce->body_limit_exceeded) {
    rbce->body_limit_exceeded = 0;
    if (NIL_P(rbce->callback_error)) {
      VALUE exc = rb_exc_new_cstr(eCurlErrFileSizeExceeded, "Maximum body size exceeded");
      CURB_OBJ_WRITE(rbce->self, &rbce->callback_error, exc);
    }
  }

  /* If a chunked transfer with unknown Content-Length grew geometrically and
   * left significant excess capacity, trim the native buffer so an unread
   * body doesn't hold unused memory. */
  if (rbce->body_buf_active && !rbce->body_materialized &&
      rbce->body_buf.data && rbce->body_buf.cap > (64 * 1024) &&
      rbce->body_buf.cap - rbce->body_buf.len > rbce->body_buf.len / 4) {
    if (rbce->body_buf.len == 0) {
      curb_native_buf_free(&rbce->body_buf);
    } else {
      char *shrunk = (char *)realloc(rbce->body_buf.data, rbce->body_buf.len);
      if (shrunk) {
        rbce->body_buf.data = shrunk;
        rbce->body_buf.cap = rbce->body_buf.len;
      }
    }
  }

  curb_easy_sync_gc_memory(rbce);
}

VALUE rb_curl_easy_take_callback_error(ruby_curl_easy *rbce) {
  VALUE exception = Qnil;

  if (!rbce) {
    return Qnil;
  }

  if (rbce->buf_oom || rbce->body_limit_exceeded) {
    rb_curl_easy_finalize_native_buffers(rbce);
  }

  exception = rbce->callback_error;
  rbce->callback_error = Qnil;
  return exception;
}

static VALUE ruby_curl_easy_take_callback_error(VALUE self) {
  ruby_curl_easy *rbce = NULL;

  rbce = ruby_curl_easy_get_handle(self);
  return rb_curl_easy_take_callback_error(rbce);
}

static VALUE ensure_clear_easy_callback_active(VALUE arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)arg;
  if (rbce) {
    rbce->callback_active = 0;
  }
  return Qnil;
}

static VALUE with_easy_callback_active(ruby_curl_easy *rbce, VALUE (*func)(VALUE), VALUE arg) {
  rbce->callback_active = 1;
  return rb_ensure(func, arg, ensure_clear_easy_callback_active, (VALUE)rbce);
}

static void ruby_curl_easy_enter_native(ruby_curl_easy *rbce) {
  if (rbce) {
    rbce->native_active++;
  }
}

static VALUE ruby_curl_easy_leave_native(VALUE arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)arg;
  if (rbce && rbce->native_active > 0) {
    rbce->native_active--;
  }
  return Qnil;
}

struct easy_callback_dispatch_args {
  ruby_curl_easy *rbce;
  VALUE (*func)(VALUE);
  VALUE arg;
};

static VALUE call_with_easy_callback_active(VALUE argp) {
  struct easy_callback_dispatch_args *args = (struct easy_callback_dispatch_args *)argp;
  return with_easy_callback_active(args->rbce, args->func, args->arg);
}

/* Execute a Ruby callback from inside libcurl using rb_protect so that neither
 * StandardError, non-StandardError exceptions (Interrupt, NoMemoryError, ...),
 * nor non-local jumps (break, return, throw) can ever longjmp across libcurl's
 * C stack frames. */
static VALUE protect_easy_callback(ruby_curl_easy *rbce,
                                   VALUE (*func)(VALUE),
                                   VALUE arg,
                                   int store_standard_errors,
                                   int *state_out) {
  struct easy_callback_dispatch_args dispatch_args;
  int state = 0;
  VALUE result;

  dispatch_args.rbce = rbce;
  dispatch_args.func = func;
  dispatch_args.arg = arg;
  result = rb_protect(call_with_easy_callback_active, (VALUE)&dispatch_args, &state);
  if (state != 0) {
    store_protected_callback_error(rbce, store_standard_errors);
    if (state_out) *state_out = state;
    return Qundef;
  }
  if (state_out) *state_out = 0;
  return result;
}

static size_t curl_read_abort_result(void) {
#ifdef CURL_READFUNC_ABORT
  return CURL_READFUNC_ABORT;
#else
  return 0;
#endif
}

static int curl_seek_fail_result(void) {
#ifdef CURL_SEEKFUNC_FAIL
  return CURL_SEEKFUNC_FAIL;
#else
  return 1;
#endif
}

static int ruby_curl_easy_body_limit_exceeded(ruby_curl_easy *rbce, size_t total) {
  curl_off_t limit = rbce->max_body_bytes;

  if (limit <= 0) {
    return 0;
  }

  if ((curl_off_t)total > limit - rbce->downloaded_body_bytes) {
    if (NIL_P(rbce->callback_error)) {
      VALUE exc = rb_exc_new_cstr(eCurlErrFileSizeExceeded, "Maximum body size exceeded");
      CURB_OBJ_WRITE(rbce->self, &rbce->callback_error, exc);
    }
    return 1;
  }

  rbce->downloaded_body_bytes += (curl_off_t)total;
  return 0;
}

/* Native C buffer sizing constants for default body/header write callbacks.
 * Using plain malloc/realloc/free keeps default callbacks 100% free of Ruby
 * VM calls so curl_multi_perform can release the GVL when no Ruby I/O
 * callbacks are armed, and eliminates per-chunk rb_protect + Hash overhead. */
#define CURB_NATIVE_BUF_PREALLOC_CAP (64 * 1024 * 1024)
#define CURB_NATIVE_BUF_HEADER_INIT_CAP 1024
#define CURB_NATIVE_BUF_BODY_INIT_CAP 4096
#define CURB_NATIVE_BUF_REUSE_BODY_MAX (64 * 1024)
#define CURB_NATIVE_BUF_REUSE_HEADER_MAX (16 * 1024)

static int curb_native_buf_reserve(curb_native_buf *buf, size_t min_cap) {
  size_t new_cap;
  char *new_data;

  if (min_cap <= buf->cap) {
    return 1;
  }

  new_cap = buf->cap;
  if (new_cap == 0) {
    new_cap = min_cap;
  } else {
    while (new_cap < min_cap) {
      if (new_cap > SIZE_MAX / 2) {
        new_cap = min_cap;
        break;
      }
      new_cap *= 2;
    }
  }

  new_data = (char *)realloc(buf->data, new_cap);
  if (!new_data) {
    return 0;
  }
  buf->data = new_data;
  buf->cap = new_cap;
  return 1;
}

struct default_ruby_write_args {
  ruby_curl_easy *rbce;
  char *stream;
  size_t total;
  VALUE opt_key;
  size_t written;
};

static VALUE default_write_ruby_fallback_protected(VALUE argp) {
  struct default_ruby_write_args *args = (struct default_ruby_write_args *)argp;
  VALUE out = rb_hash_aref(args->rbce->opts, args->opt_key);
  if (NIL_P(out)) {
    out = rb_str_buf_new(0);
    rb_hash_aset(args->rbce->opts, args->opt_key, out);
  }
  rb_str_buf_cat(out, args->stream, (long)args->total);
  args->written = args->total;
  return Qnil;
}

static size_t default_write_ruby_fallback(ruby_curl_easy *rbce,
                                          char *stream,
                                          size_t total,
                                          VALUE opt_key) {
  struct default_ruby_write_args args = { rbce, stream, total, opt_key, 0 };
  int state = 0;

  rb_protect(default_write_ruby_fallback_protected, (VALUE)&args, &state);
  if (state != 0) {
    store_protected_callback_error(rbce, 1);
    return 0;
  }
  return args.written;
}

/* Default body handler appends to native C body_buf (GVL-free safe) */
static size_t default_body_handler(char *stream,
                                   size_t size,
                                   size_t nmemb,
                                   void *userdata) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)userdata;
  size_t total;
  size_t needed;

  if (size != 0 && nmemb > SIZE_MAX / size) {
    rbce->buf_oom = 1;
    return 0;
  }
  total = size * nmemb;

  if (rbce->max_body_bytes > 0) {
    if ((curl_off_t)total > rbce->max_body_bytes - rbce->downloaded_body_bytes) {
      rbce->body_limit_exceeded = 1;
      return 0;
    }
    rbce->downloaded_body_bytes += (curl_off_t)total;
  }

  if (rbce->body_ruby_fallback) {
    return default_write_ruby_fallback(rbce, stream, total, sym_body_data);
  }

  if (total == 0) {
    return 0;
  }

  if (rbce->body_buf.len > SIZE_MAX - total) {
    rbce->buf_oom = 1;
    return 0;
  }
  needed = rbce->body_buf.len + total;

  if (rbce->body_buf.len == 0) {
    size_t target = needed < CURB_NATIVE_BUF_BODY_INIT_CAP ? CURB_NATIVE_BUF_BODY_INIT_CAP : needed;
#ifdef HAVE_CURLINFO_CONTENT_LENGTH_DOWNLOAD_T
    curl_off_t cl = -1;
    if (curl_easy_getinfo(rbce->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl) == CURLE_OK && cl > 0) {
      curl_off_t cap_cl = cl;
      if (rbce->max_body_bytes > 0 && cap_cl > rbce->max_body_bytes) {
        cap_cl = rbce->max_body_bytes;
      }
      if (cap_cl > (curl_off_t)CURB_NATIVE_BUF_PREALLOC_CAP) {
        cap_cl = (curl_off_t)CURB_NATIVE_BUF_PREALLOC_CAP;
      }
      target = (size_t)cap_cl > needed ? (size_t)cap_cl : needed;
    }
#endif
    if (target > rbce->body_buf.cap) {
      if (!curb_native_buf_reserve(&rbce->body_buf, target)) {
        if (target == needed || !curb_native_buf_reserve(&rbce->body_buf, needed)) {
          rbce->buf_oom = 1;
          return 0;
        }
      }
    }
  } else if (needed > rbce->body_buf.cap) {
    if (!curb_native_buf_reserve(&rbce->body_buf, needed)) {
      rbce->buf_oom = 1;
      return 0;
    }
  }

  memcpy(rbce->body_buf.data + rbce->body_buf.len, stream, total);
  rbce->body_buf.len = needed;
  return total;
}

/* Default header handler appends to native C header_buf (GVL-free safe) */
static size_t default_header_handler(char *stream,
                                     size_t size,
                                     size_t nmemb,
                                     void *userdata) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)userdata;
  size_t total;
  size_t needed;

  if (size != 0 && nmemb > SIZE_MAX / size) {
    rbce->buf_oom = 1;
    return 0;
  }
  total = size * nmemb;
  if (rbce->header_ruby_fallback) {
    return default_write_ruby_fallback(rbce, stream, total, sym_header_data);
  }
  if (total == 0) {
    return 0;
  }

  if (rbce->header_buf.len > SIZE_MAX - total) {
    rbce->buf_oom = 1;
    return 0;
  }
  needed = rbce->header_buf.len + total;

  if (rbce->header_buf.len == 0 && rbce->header_buf.cap < CURB_NATIVE_BUF_HEADER_INIT_CAP) {
    size_t target = needed < CURB_NATIVE_BUF_HEADER_INIT_CAP ? CURB_NATIVE_BUF_HEADER_INIT_CAP : needed;
    if (!curb_native_buf_reserve(&rbce->header_buf, target)) {
      if (target == needed || !curb_native_buf_reserve(&rbce->header_buf, needed)) {
        rbce->buf_oom = 1;
        return 0;
      }
    }
  } else if (needed > rbce->header_buf.cap) {
    if (!curb_native_buf_reserve(&rbce->header_buf, needed)) {
      rbce->buf_oom = 1;
      return 0;
    }
  }

  memcpy(rbce->header_buf.data + rbce->header_buf.len, stream, total);
  rbce->header_buf.len = needed;
  return total;
}

struct read_handler_args {
  ruby_curl_easy *rbce;
  void *ptr;
  size_t read_bytes;
  size_t result;
};

static VALUE read_data_handler_protected(VALUE argp) {
  struct read_handler_args *args = (struct read_handler_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  size_t read_bytes = args->read_bytes;
  VALUE upload = rb_hash_aref(rbce->opts, sym_upload);
  VALUE stream;

  if (NIL_P(upload)) {
    args->result = curl_read_abort_result();
    return Qnil;
  }

  stream = ruby_curl_upload_stream_get(upload);

  if (rb_respond_to(stream, idRead)) {
    VALUE str = rb_funcall(stream, idRead, 1, ULONG2NUM((unsigned long)read_bytes));
    if (!NIL_P(str)) {
      size_t str_len;
      StringValue(str);
      str_len = (size_t)RSTRING_LEN(str);
      if (str_len > read_bytes) {
        snprintf(rbce->err_buf, CURL_ERROR_SIZE, "read callback returned more data than requested");
        args->result = curl_read_abort_result();
        return Qnil;
      }
      memcpy(args->ptr, RSTRING_PTR(str), str_len);
      RB_GC_GUARD(str);
      args->result = str_len;
    } else {
      args->result = 0;
    }
  } else if (rb_respond_to(stream, idToS)) {
    ruby_curl_upload *rbcu;
    VALUE str;
    size_t len;
    size_t remaining;
    char *str_ptr;

    TypedData_Get_Struct(upload, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);
    str = rb_funcall(stream, idToS, 0);
    StringValue(str);

    len = (size_t)RSTRING_LEN(str);
    if (rbcu->offset >= len) {
      args->result = 0;
      return Qnil;
    }

    remaining = len - rbcu->offset;
    str_ptr = RSTRING_PTR(str);

    if (remaining <= read_bytes) {
      if (remaining > 0) {
        memcpy(args->ptr, str_ptr + rbcu->offset, remaining);
        rbcu->offset += remaining;
      }
      RB_GC_GUARD(str);
      args->result = remaining;
    } else {
      memcpy(args->ptr, str_ptr + rbcu->offset, read_bytes);
      rbcu->offset += read_bytes;
      RB_GC_GUARD(str);
      args->result = read_bytes;
    }
  } else {
    args->result = 0;
  }

  return Qnil;
}

// size_t function( void *ptr, size_t size, size_t nmemb, void *stream);
static size_t read_data_handler(void *ptr,
                                size_t size,
                                size_t nmemb,
                                ruby_curl_easy *rbce) {
  struct read_handler_args args = { rbce, ptr, size * nmemb, 0 };
  int state = 0;

  protect_easy_callback(rbce, read_data_handler_protected, (VALUE)&args, 1, &state);
  if (state != 0) {
    return curl_read_abort_result();
  }
  return args.result;
}

struct seek_handler_args {
  ruby_curl_easy *rbce;
  curl_off_t offset;
  int origin;
  int result;
};

static VALUE seek_data_handler_protected(VALUE argp) {
  struct seek_handler_args *args = (struct seek_handler_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  VALUE upload = rb_hash_aref(rbce->opts, sym_upload);
  VALUE stream;

  if (NIL_P(upload)) {
    args->result = curl_seek_fail_result();
    return Qnil;
  }

  stream = ruby_curl_upload_stream_get(upload);

  if (rb_respond_to(stream, idSeek)) {
    rb_funcall(stream, idSeek, 2, LL2NUM(args->offset), INT2NUM(args->origin));
    args->result = 0;
  } else {
    ruby_curl_upload *rbcu;
    if (args->origin != SEEK_SET || args->offset < 0) {
      args->result = curl_seek_fail_result();
      return Qnil;
    }
    TypedData_Get_Struct(upload, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);
    rbcu->offset = (size_t)args->offset;
    args->result = 0;
  }

  return Qnil;
}

static int seek_data_handler(ruby_curl_easy *rbce,
                             curl_off_t offset,
                             int origin) {
  struct seek_handler_args args = { rbce, offset, origin, 0 };
  int state = 0;

  protect_easy_callback(rbce, seek_data_handler_protected, (VALUE)&args, 1, &state);
  if (state != 0) {
    return curl_seek_fail_result();
  }
  return args.result;
}

static size_t proc_data_handler(char *stream,
                                size_t size,
                                size_t nmemb,
                                VALUE proc) {
  VALUE procret;

  procret = rb_funcall(proc, idCall, 1, rb_str_new(stream, size * nmemb));

  switch (rb_type(procret)) {
    case T_FIXNUM:
      return FIX2LONG(procret);
    case T_BIGNUM:
      return NUM2LONG(procret);
    default:
      rb_warn("Curl data handlers should return the number of bytes read as an Integer");
      return size * nmemb;
  }
}

struct proc_data_call_args {
  ruby_curl_easy *rbce;
  char *stream;
  size_t size;
  size_t nmemb;
  VALUE opt_key;
  int check_body_limit;
  size_t written;
};

static VALUE call_proc_data_handler_wrapped(VALUE argp) {
  struct proc_data_call_args *args = (struct proc_data_call_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  VALUE proc;

  if (args->check_body_limit && ruby_curl_easy_body_limit_exceeded(rbce, args->size * args->nmemb)) {
    args->written = 0;
    return Qnil;
  }

  proc = rb_hash_aref(rbce->opts, args->opt_key);
  args->written = proc_data_handler(args->stream, args->size, args->nmemb, proc);
  return Qnil;
}

static size_t proc_data_handler_body(char *stream,
                                     size_t size,
                                     size_t nmemb,
                                     ruby_curl_easy *rbce)
{
  struct proc_data_call_args args = { rbce, stream, size, nmemb, sym_body_proc, 1, 0 };
  int state = 0;

  protect_easy_callback(rbce, call_proc_data_handler_wrapped, (VALUE)&args, 1, &state);
  if (state != 0) {
    return 0;
  }
  return args.written;
}

static size_t proc_data_handler_header(char *stream,
                                       size_t size,
                                       size_t nmemb,
                                       ruby_curl_easy *rbce)
{
  struct proc_data_call_args args = { rbce, stream, size, nmemb, sym_header_proc, 0, 0 };
  int state = 0;

  protect_easy_callback(rbce, call_proc_data_handler_wrapped, (VALUE)&args, 1, &state);
  if (state != 0) {
    return 0;
  }
  return args.written;
}

/* CURLOPT_PROGRESSFUNCTION callback (deprecated since 7.32.0) */
#ifndef HAVE_CURLOPT_XFERINFOFUNCTION
struct progress_call_args {
  ruby_curl_easy *rbce;
  double dltotal;
  double dlnow;
  double ultotal;
  double ulnow;
  int abort;
};

static VALUE call_progress_handler_protected(VALUE argp) {
  struct progress_call_args *args = (struct progress_call_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  VALUE proc = rb_hash_aref(rbce->opts, sym_progress_proc);
  VALUE procret;

  if (NIL_P(proc)) {
    args->abort = 0;
    return Qnil;
  }

  procret = rb_funcall(proc, idCall, 4,
                       rb_float_new(args->dltotal),
                       rb_float_new(args->dlnow),
                       rb_float_new(args->ultotal),
                       rb_float_new(args->ulnow));
  args->abort = (procret == Qfalse || procret == Qnil) ? 1 : 0;
  return Qnil;
}

static int proc_progress_handler(void *clientp,
                                 double dltotal,
                                 double dlnow,
                                 double ultotal,
                                 double ulnow) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)clientp;
  struct progress_call_args args = { rbce, dltotal, dlnow, ultotal, ulnow, 0 };
  int state = 0;

  protect_easy_callback(rbce, call_progress_handler_protected, (VALUE)&args, 0, &state);
  if (state != 0 || args.abort) {
    return -1;
  }
  return 0;
}
#endif

/* CURLOPT_XFERINFOFUNCTION callback (since 7.32.0, replaces PROGRESSFUNCTION) */
#ifdef HAVE_CURLOPT_XFERINFOFUNCTION
struct xferinfo_call_args {
  ruby_curl_easy *rbce;
  curl_off_t dltotal;
  curl_off_t dlnow;
  curl_off_t ultotal;
  curl_off_t ulnow;
  int abort;
};

static VALUE call_xferinfo_handler_protected(VALUE argp) {
  struct xferinfo_call_args *args = (struct xferinfo_call_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  VALUE proc = rb_hash_aref(rbce->opts, sym_progress_proc);
  VALUE procret;

  if (NIL_P(proc)) {
    args->abort = 0;
    return Qnil;
  }

  procret = rb_funcall(proc, idCall, 4,
                       LL2NUM(args->dltotal),
                       LL2NUM(args->dlnow),
                       LL2NUM(args->ultotal),
                       LL2NUM(args->ulnow));
  args->abort = (procret == Qfalse || procret == Qnil) ? 1 : 0;
  return Qnil;
}

static int proc_xferinfo_handler(void *clientp,
                                 curl_off_t dltotal,
                                 curl_off_t dlnow,
                                 curl_off_t ultotal,
                                 curl_off_t ulnow) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)clientp;
  struct xferinfo_call_args args = { rbce, dltotal, dlnow, ultotal, ulnow, 0 };
  int state = 0;

  protect_easy_callback(rbce, call_xferinfo_handler_protected, (VALUE)&args, 0, &state);
  if (state != 0 || args.abort) {
    return -1;
  }
  return 0;
}
#endif

struct debug_call_args {
  ruby_curl_easy *rbce;
  curl_infotype type;
  char *data;
  size_t data_len;
};

static VALUE call_debug_handler_protected(VALUE argp) {
  struct debug_call_args *args = (struct debug_call_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  VALUE proc = rb_hash_aref(rbce->opts, sym_debug_proc);

  if (!NIL_P(proc)) {
    rb_funcall(proc, idCall, 2, INT2NUM(args->type), rb_str_new(args->data, (long)args->data_len));
  }
  return Qnil;
}

static int proc_debug_handler(CURL *curl,
                              curl_infotype type,
                              char *data,
                              size_t data_len,
                              void *clientp) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)clientp;
  struct debug_call_args args = { rbce, type, data, data_len };
  int state = 0;
  (void)curl;

  /* libcurl ignores the return value of CURLOPT_DEBUGFUNCTION on abort, so
   * StandardError is swallowed (matching legacy behavior) while non-StandardError
   * exceptions are recorded on rbce without longjmping across libcurl frames. */
  protect_easy_callback(rbce, call_debug_handler_protected, (VALUE)&args, 0, &state);
  return 0;
}

/* ================== MARK/FREE/SIZE FUNCS ==================*/
static void curl_easy_mark(void *ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)ptr;
  if (rbce) {
    if (!NIL_P(rbce->self)) { CURB_GC_MARK_MOVABLE(rbce->self); }
    if (!NIL_P(rbce->opts)) { CURB_GC_MARK_MOVABLE(rbce->opts); }
    if (!NIL_P(rbce->multi)) { CURB_GC_MARK_MOVABLE(rbce->multi); }
    if (!NIL_P(rbce->callback_error)) { CURB_GC_MARK_MOVABLE(rbce->callback_error); }
#ifndef HAVE_CURLOPT_COPYPOSTFIELDS
    /* libcurl holds a raw pointer into borrowed_post_body; keep it pinned. */
    rb_gc_mark(rbce->borrowed_post_body);
#endif
  }
}

#ifdef HAVE_RB_GC_LOCATION
static void curl_easy_compact(void *ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)ptr;
  if (rbce) {
    if (!NIL_P(rbce->self)) { rbce->self = CURB_GC_LOCATION(rbce->self); }
    if (!NIL_P(rbce->opts)) { rbce->opts = CURB_GC_LOCATION(rbce->opts); }
    if (!NIL_P(rbce->multi)) { rbce->multi = CURB_GC_LOCATION(rbce->multi); }
    if (!NIL_P(rbce->callback_error)) { rbce->callback_error = CURB_GC_LOCATION(rbce->callback_error); }
  }
}
#endif

static void ruby_curl_easy_clear_headers_list(ruby_curl_easy *rbce) {
  if (!rbce || !rbce->curl_headers) {
    return;
  }
  if (rbce->curl) {
    curl_easy_setopt(rbce->curl, CURLOPT_HTTPHEADER, NULL);
  }
  curl_slist_free_all(rbce->curl_headers);
  rbce->curl_headers = NULL;
}

static void ruby_curl_easy_clear_proxy_headers_list(ruby_curl_easy *rbce) {
  if (!rbce || !rbce->curl_proxy_headers) {
    return;
  }
#ifdef HAVE_CURLOPT_PROXYHEADER
  if (rbce->curl) {
    curl_easy_setopt(rbce->curl, CURLOPT_PROXYHEADER, NULL);
  }
#endif
  curl_slist_free_all(rbce->curl_proxy_headers);
  rbce->curl_proxy_headers = NULL;
}

static void ruby_curl_easy_clear_ftp_commands_list(ruby_curl_easy *rbce) {
  if (!rbce || !rbce->curl_ftp_commands) {
    return;
  }
  if (rbce->curl) {
    curl_easy_setopt(rbce->curl, CURLOPT_QUOTE, NULL);
  }
  curl_slist_free_all(rbce->curl_ftp_commands);
  rbce->curl_ftp_commands = NULL;
}

static void ruby_curl_easy_clear_resolve_list(ruby_curl_easy *rbce) {
  if (!rbce || !rbce->curl_resolve) {
    return;
  }
#ifdef HAVE_CURLOPT_RESOLVE
  if (rbce->curl) {
    curl_easy_setopt(rbce->curl, CURLOPT_RESOLVE, NULL);
  }
#endif
  curl_slist_free_all(rbce->curl_resolve);
  rbce->curl_resolve = NULL;
}

static void ruby_curl_easy_clear_connect_to_list(ruby_curl_easy *rbce) {
  if (!rbce || !rbce->curl_connect_to) {
    return;
  }
#ifdef HAVE_CURLOPT_CONNECT_TO
  if (rbce->curl) {
    curl_easy_setopt(rbce->curl, CURLOPT_CONNECT_TO, NULL);
  }
#endif
  curl_slist_free_all(rbce->curl_connect_to);
  rbce->curl_connect_to = NULL;
}

static void ruby_curl_easy_clear_setup_lists(ruby_curl_easy *rbce) {
  ruby_curl_easy_clear_headers_list(rbce);
  ruby_curl_easy_clear_proxy_headers_list(rbce);
  ruby_curl_easy_clear_ftp_commands_list(rbce);
  ruby_curl_easy_clear_resolve_list(rbce);
  ruby_curl_easy_clear_connect_to_list(rbce);
}

/* Legacy wrapper for external callers */
void ruby_curl_easy_mark(ruby_curl_easy *rbce) {
  curl_easy_mark((void *)rbce);
}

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

/* Explicit lifecycle operations can update Ruby bookkeeping; the GC free
 * path below must remain allocation-free. */
static void ruby_curl_easy_detach(VALUE self, ruby_curl_easy *rbce) {
  VALUE multi = rbce->multi;
  ruby_curl_multi *rbcm = ruby_curl_multi_pointer_if_compatible(multi);
  if (rbcm) {
    CURLMcode result = rb_curl_multi_detach_easy(rbcm, rbce);
    if (result != CURLM_OK) raise_curl_multi_error_exception(result);
    rb_curl_multi_remove_request_reference(multi, self);
  }
  rbce->multi = Qnil;
}

/* Release the curb-owned CURLOPT_STDERR stream. Callers must first stop
 * libcurl from using it (cleanup, reset, or setopt of a replacement). */
static void ruby_curl_easy_close_stderr_file(ruby_curl_easy *rbce) {
  FILE *fp = rbce->stderr_file;
  if (fp) {
    rbce->stderr_file = NULL;
    fclose(fp);
  }
}

/* Open a stream curb owns on a duplicate of fd, so its lifetime is
 * independent of the Ruby IO it came from. */
static FILE *ruby_curl_easy_dup_stderr_file(int fd) {
  FILE *fp;
  int dup_fd = rb_cloexec_dup(fd);
  if (dup_fd < 0) {
    rb_sys_fail("dup(CURLOPT_STDERR)");
  }
  rb_update_max_fd(dup_fd);
  /* "w" on an existing descriptor neither truncates nor changes O_APPEND. */
  fp = fdopen(dup_fd, "w");
  if (!fp) {
    int saved_errno = errno;
    close(dup_fd);
    errno = saved_errno;
    rb_sys_fail("fdopen(CURLOPT_STDERR)");
  }
  return fp;
}

static void ruby_curl_easy_free(ruby_curl_easy *rbce) {
  int inherited_attached = 0;

  if (!rbce) {
    return;
  }

  /* Never dereference rbce->multi (a Ruby VALUE) inside dfree: under lazy
   * sweep another unreachable object's slot/page may already be swept or
   * recycled. Detach only through the pure C attached_multi link, which both
   * sides maintain and clear on teardown. */
  if (rbce->attached_multi) {
    ruby_curl_multi *rbcm = (ruby_curl_multi *)rbce->attached_multi;
    inherited_attached = !rb_curl_multi_same_process(rbcm);
    rbce->attached_multi = NULL;
    rbce->multi = Qnil;
    if (rb_curl_multi_detach_easy(rbcm, rbce) != CURLM_OK) {
      /* rbce is about to be freed unconditionally; never leave a dangling entry
       * in rbcm->attached even if curl_multi_remove_handle returned an error. */
      rb_curl_multi_forget_easy(rbcm, rbce);
    }
  } else {
    rbce->multi = Qnil;
  }
  if (rbce->inherited_multi_attached) {
    inherited_attached = 1;
    rbce->inherited_multi_attached = 0;
  }

  ruby_curl_easy_clear_headers_list(rbce);
  ruby_curl_easy_clear_proxy_headers_list(rbce);
  ruby_curl_easy_clear_ftp_commands_list(rbce);
  ruby_curl_easy_clear_resolve_list(rbce);
  ruby_curl_easy_clear_connect_to_list(rbce);
  curb_clear_network_allowed_cidr_rules(rbce);
  curb_clear_network_allowed_hosts(rbce);
  curb_native_buf_free(&rbce->body_buf);
  curb_native_buf_free(&rbce->header_buf);
  curb_easy_sync_gc_memory(rbce);
  rbce->body_buf_active = 0;
  rbce->header_buf_active = 0;
  rbce->body_materialized = 0;
  rbce->header_materialized = 0;
  rbce->body_ruby_fallback = 0;
  rbce->header_ruby_fallback = 0;
  rbce->body_limit_exceeded = 0;
  rbce->buf_oom = 0;
  rbce->has_ruby_io_callbacks = 0;
  rbce->multi_counted_ruby_io_callbacks = 0;

  if (rbce->curl) {
    if (!inherited_attached) {
      /* disable any progress or debug events */
      curl_easy_setopt(rbce->curl, CURLOPT_WRITEFUNCTION, NULL);
      curl_easy_setopt(rbce->curl, CURLOPT_WRITEDATA, NULL);
      curl_easy_setopt(rbce->curl, CURLOPT_HEADERFUNCTION, NULL);
      curl_easy_setopt(rbce->curl, CURLOPT_HEADERDATA, NULL);
      curl_easy_setopt(rbce->curl, CURLOPT_DEBUGFUNCTION, NULL);
      curl_easy_setopt(rbce->curl, CURLOPT_DEBUGDATA, NULL);
      curl_easy_setopt(rbce->curl, CURLOPT_VERBOSE, 0);
#ifdef HAVE_CURLOPT_XFERINFOFUNCTION
      curl_easy_setopt(rbce->curl, CURLOPT_XFERINFOFUNCTION, NULL);
#else
      curl_easy_setopt(rbce->curl, CURLOPT_PROGRESSFUNCTION, NULL);
#endif
      curl_easy_setopt(rbce->curl, CURLOPT_NOPROGRESS, 1);
#ifdef CURB_HAVE_OPENSOCKET_NETWORK_POLICY
      curl_easy_setopt(rbce->curl, CURLOPT_OPENSOCKETFUNCTION, NULL);
      curl_easy_setopt(rbce->curl, CURLOPT_OPENSOCKETDATA, NULL);
#endif
      curl_easy_cleanup(rbce->curl);
    } else {
      rb_curl_multi_abandon_inherited_ptr(rbce->curl);
    }
    rbce->curl = NULL;
  }
  /* After cleanup: libcurl may log while closing connections. */
  ruby_curl_easy_close_stderr_file(rbce);

  rbce->self = Qnil;
}

/* TypedData-compatible free function */
static void curl_easy_free(void *ptr) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)ptr;
  if (rbce) {
    ruby_curl_easy_free(rbce);
    xfree(rbce);
  }
}

/* Legacy wrapper for external callers (e.g., curb_multi) */
void ruby_curl_easy_free_wrapper(ruby_curl_easy *rbce) {
  curl_easy_free((void *)rbce);
}

static size_t curl_easy_memsize(const void *ptr) {
  const ruby_curl_easy *rbce = (const ruby_curl_easy *)ptr;
  size_t size = sizeof(ruby_curl_easy);
  /* Note: We don't count curl_slist or CURL handle memory as they're
   * managed by libcurl and would require complex introspection */
  /* ObjectSpace can inspect this handle while libcurl grows the buffers
   * without the GVL. Use the last GVL-held snapshot during perform. */
  if (rbce && rbce->attached_multi &&
      ((const ruby_curl_multi *)rbce->attached_multi)->perform_active) {
    size += rbce->gc_accounted_bytes;
  } else if (rbce) {
    size += rbce->body_buf.cap + rbce->header_buf.cap;
  }
  return size;
}

const rb_data_type_t ruby_curl_easy_data_type = {
  "Curl::Easy",
  {
    curl_easy_mark,
    curl_easy_free,
    curl_easy_memsize,
#ifdef RUBY_TYPED_FREE_IMMEDIATELY
#  ifdef HAVE_RB_GC_LOCATION
    curl_easy_compact,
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


void ruby_curl_easy_check_access(ruby_curl_easy *rbce) {
  if (rbce->multipart_building) {
    rb_raise(rb_eRuntimeError, "Cannot access an active curl handle during multipart construction");
  }
  rb_curl_multi_check_easy_thread(rbce);
}

static void ruby_curl_easy_check_idle(ruby_curl_easy *rbce) {
  ruby_curl_easy_check_access(rbce);
  if (rbce->setup_active) {
    rb_raise(rb_eRuntimeError, "Cannot modify a curl handle while it is being set up");
  }
  if (rb_curl_multi_easy_performing(rbce)) {
    rb_raise(rb_eRuntimeError, "Cannot modify an active curl handle during perform");
  }
}

/* Replace rbce->curl with a fresh, unattached curl_easy_duphandle() copy in a
 * forked child so the easy handle can be re-attached or reused without calling
 * curl_multi_remove_handle() on the parent's inherited CURLM*. When
 * old_curl_out is non-NULL, ownership of the old CURL* is returned to the
 * caller (which can clean it up after neutering inherited sockets); otherwise
 * it is retained on the abandoned list. */
int rb_curl_easy_reclone_for_child(ruby_curl_easy *rbce, CURL **old_curl_out) {
  CURL *old_curl;
  CURL *new_curl;
  CURLcode ecode;

  if (old_curl_out) {
    *old_curl_out = NULL;
  }
  if (!rbce || !rbce->curl) {
    if (rbce) {
      rbce->inherited_multi_attached = 0;
    }
    return 1;
  }

  old_curl = rbce->curl;
#ifdef HAVE_CURL_EASY_DUPHANDLE
  new_curl = curl_easy_duphandle(old_curl);
  if (!new_curl) {
    return 0;
  }
  curl_easy_setopt(new_curl, CURLOPT_ERRORBUFFER, rbce->err_buf);
  ecode = curl_easy_setopt(new_curl, CURLOPT_PRIVATE, (void *)rbce);
  if (ecode != CURLE_OK) {
    curl_easy_cleanup(new_curl);
    return 0;
  }
  rbce->curl = new_curl;
  rbce->inherited_multi_attached = 0;
  if (old_curl_out) {
    *old_curl_out = old_curl;
  } else {
    rb_curl_multi_abandon_inherited_ptr(old_curl);
  }
  return 1;
#else
  (void)old_curl;
  (void)new_curl;
  (void)ecode;
  return 0;
#endif
}

/* Public entry points must not pass an uninitialized handle to libcurl. */
ruby_curl_easy *ruby_curl_easy_get_handle(VALUE self) {
  ruby_curl_easy *rbce;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  if (!rbce->curl) {
    rb_raise(eCurlErrFailedInit, "Curl::Easy handle is not initialized");
  }
  ruby_curl_easy_check_access(rbce);
  if (rbce->inherited_multi_attached && !rb_curl_easy_reclone_for_child(rbce, NULL)) {
    rb_raise(eCurlErrFailedInit, "Failed to detach inherited Curl::Easy handle after fork");
  }
  return rbce;
}

/* Entry points that hand libcurl new request state (bodies, verbs, setup)
 * must not run while libcurl is still using the old state: replacing it
 * mid-transfer frees buffers libcurl is reading (use-after-free). */
static ruby_curl_easy *ruby_curl_easy_get_idle_handle(VALUE self) {
  ruby_curl_easy *rbce = ruby_curl_easy_get_handle(self);
  ruby_curl_easy_check_idle(rbce);
  return rbce;
}

/* Keep libcurl's typed getinfo arguments while checking every result. */
#define CURB_GETINFO(handle, info, output) do { \
  CURLcode info_result = curl_easy_getinfo(handle, info, output); \
  if (info_result != CURLE_OK) { \
    raise_curl_easy_error_exception(info_result); \
  } \
} while (0)

/* ================= ALLOC METHODS ====================*/

static void ruby_curl_easy_zero(VALUE self, ruby_curl_easy *rbce) {
  CURB_OBJ_WRITE(self, &rbce->opts, rb_hash_new());
#ifndef HAVE_CURLOPT_COPYPOSTFIELDS
  rbce->borrowed_post_body = Qnil;
#endif

  memset(rbce->err_buf, 0, CURL_ERROR_SIZE);
  memset(rbce->unsafe_destination_error, 0, CURL_ERROR_SIZE);

  rbce->self = Qnil;
  rbce->curl_headers = NULL;
  rbce->curl_proxy_headers = NULL;
  rbce->curl_ftp_commands = NULL;
  rbce->curl_resolve = NULL;
  rbce->curl_connect_to = NULL;
  rbce->network_allowed_cidr_rules = NULL;
  rbce->network_allowed_hosts = NULL;
  rbce->network_allowed_cidr_rule_count = 0;
  rbce->network_allowed_host_count = 0;
  rbce->network_allowed_cidr_rules_set = 0;
  rbce->network_allowed_hosts_set = 0;
  rbce->body_buf.data = NULL;
  rbce->body_buf.len = 0;
  rbce->body_buf.cap = 0;
  rbce->header_buf.data = NULL;
  rbce->header_buf.len = 0;
  rbce->header_buf.cap = 0;
  rbce->body_buf_active = 0;
  rbce->header_buf_active = 0;
  rbce->body_materialized = 0;
  rbce->header_materialized = 0;
  rbce->body_ruby_fallback = 0;
  rbce->header_ruby_fallback = 0;
  rbce->body_limit_exceeded = 0;
  rbce->buf_oom = 0;
  rbce->has_ruby_io_callbacks = 0;
  rbce->multi_counted_ruby_io_callbacks = 0;
  rbce->inherited_multi_attached = 0;
  rbce->attached_multi = NULL;
  /* Callers that may hold a stream close it before zeroing. */
  rbce->stderr_file = NULL;

  /* various-typed opts */
  rbce->local_port = 0;
  rbce->local_port_range = 0;
  rbce->proxy_port = 0;
  rbce->proxy_type = -1;
  rbce->http_auth_types = 0;
  rbce->proxy_auth_types = 0;
  rbce->max_redirs = -1;
  rbce->max_redirs_set = 0;
  rbce->protocols_set = 0;
  rbce->timeout = 0;
  rbce->timeout_ms = 0;
  rbce->connect_timeout = 0;
  rbce->connect_timeout_ms = 0;
  rbce->dns_cache_timeout = 60;
  rbce->ftp_response_timeout = 0;
  rbce->low_speed_limit = 0;
  rbce->low_speed_time = 0;
  rbce->max_send_speed_large = 0;
  rbce->max_recv_speed_large = 0;
  rbce->ssl_version = -1;
  rbce->use_ssl = -1;
  rbce->ftp_filemethod = -1;
  rbce->http_version = CURL_HTTP_VERSION_NONE;
  rbce->resolve_mode = CURL_IPRESOLVE_WHATEVER;
  rbce->network_policy = CURB_NETWORK_POLICY_NONE;

  /* bool opts */
  rbce->proxy_tunnel = 0;
  rbce->fetch_file_time = 0;
  rbce->ssl_verify_peer = 1;
  rbce->ssl_verify_host = 2;
  rbce->header_in_body = 0;
  rbce->use_netrc = 0;
  rbce->follow_location = 0;
  rbce->unrestricted_auth = 0;
  rbce->verbose = 0;
  rbce->multipart_form_post = 0;
  rbce->multipart_form_active = 0;
  rbce->multipart_building = 0;
  rbce->enable_cookies = 0;
  rbce->cookielist_engine_enabled = 0;
  rbce->ignore_content_length = 0;
  rbce->callback_active = 0;
  rbce->unsafe_destination_blocked = 0;
  rbce->allow_proxy = 0;
  rbce->allow_unix_socket = 0;
  rbce->forbid_reuse_set = 0;
  rbce->setup_active = 0;
  rbce->native_active = 0;
  rbce->forbid_reuse = 0;
  rbce->callback_error = Qnil;
  rbce->safety_mutation_seq++;
  rbce->safety_policy_version++;
  rbce->max_body_bytes = 0;
  rbce->last_result = 0;
}

/*
 * Allocate space for a Curl::Easy instance.
 */
static VALUE ruby_curl_easy_allocate(VALUE klass) {
  ruby_curl_easy *rbce;
  /* Wrap a zeroed struct before ruby_curl_easy_zero allocates the opts hash:
   * the hash is only reachable by the GC once a Ruby object owns the struct.
   * Zeroed native pointers also keep the free function safe if that
   * allocation raises. */
  VALUE self = TypedData_Make_Struct(klass, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  rbce->opts  = Qnil;
  rbce->multi = Qnil;
  rbce->self = Qnil;
  rbce->callback_error = Qnil;
#ifndef HAVE_CURLOPT_COPYPOSTFIELDS
  rbce->borrowed_post_body = Qnil;
#endif
  ruby_curl_easy_zero(self, rbce);
  RB_GC_GUARD(self);
  return self;
}

/*
 * call-seq:
 *   Curl::Easy.new                                   => #<Curl::Easy...>
 *   Curl::Easy.new(url = nil)                        => #<Curl::Easy...>
 *   Curl::Easy.new(url = nil) { |self| ... }         => #<Curl::Easy...>
 *
 * Initialize a new Curl::Easy instance, optionally supplying the URL.
 * The block form allows further configuration to be supplied before
 * the instance is returned.
 */
static VALUE ruby_curl_easy_initialize(int argc, VALUE *argv, VALUE self) {
  CURLcode ecode;
  VALUE url, blk;
  ruby_curl_easy *rbce;

  rb_scan_args(argc, argv, "01&", &url, &blk);

  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);

  if (rbce->callback_active || rbce->native_active) {
    rb_raise(rb_eRuntimeError, "Cannot initialize an active curl handle");
  }

  ruby_curl_easy_check_idle(rbce);
  ruby_curl_easy_detach(self, rbce);

  /* Detach and release any previous handle and its owned option lists. */
  ruby_curl_easy_free(rbce);

  /* handler */
  rbce->curl = curl_easy_init();
  if (!rbce->curl) {
    rb_raise(eCurlErrFailedInit, "Failed to initialize easy handle");
  }

  rbce->multi = Qnil;
  rbce->opts  = Qnil;

  ruby_curl_easy_zero(self, rbce);
  CURB_OBJ_WRITE(self, &rbce->self, self);

  curb_easy_apply_thread_defaults(rbce);
  curl_easy_setopt(rbce->curl, CURLOPT_ERRORBUFFER, &rbce->err_buf);

  rb_easy_set("url", url);

  /* set the pointer to the curl handle */
  ecode = curl_easy_setopt(rbce->curl, CURLOPT_PRIVATE, (void*)rbce);
  if (ecode != CURLE_OK) {
    raise_curl_easy_error_exception(ecode);
  }

  if (blk != Qnil) {
    rb_funcall(blk, idCall, 1, self);
  }

  return self;
}

/* Append to a curl_slist in O(1) by tracking the tail node. Using
 * curl_slist_append(NULL, str) allocates via libcurl's own allocator so
 * curl_slist_free_all(*head) stays safe across all libcurl builds without
 * libcurl's O(n) tail traversal on every append. */
static struct curl_slist *curb_slist_append_tail(struct curl_slist **head,
                                                 struct curl_slist **tail,
                                                 const char *str) {
  struct curl_slist *node = curl_slist_append(NULL, str);
  if (!node) {
    return NULL;
  }
  if (*tail) {
    (*tail)->next = node;
  } else {
    *head = node;
  }
  *tail = node;
  return node;
}

/* Helper to duplicate a curl_slist in O(n) */
static struct curl_slist *duplicate_curl_slist(struct curl_slist *list) {
    struct curl_slist *dup = NULL;
    struct curl_slist *tail = NULL;
    struct curl_slist *tmp;
    for (tmp = list; tmp; tmp = tmp->next) {
        if (!curb_slist_append_tail(&dup, &tail, tmp->data)) {
            if (dup) { curl_slist_free_all(dup); }
            rb_raise(rb_eNoMemError, "Failed to duplicate curl_slist");
        }
    }
    return dup;
}

static VALUE duplicate_upload(VALUE upload) {
  ruby_curl_upload *rbcu, *newrbcu;
  VALUE new_upload;

  if (NIL_P(upload)) {
    return Qnil;
  }

  TypedData_Get_Struct(upload, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);

  new_upload = ruby_curl_upload_new(cCurlUpload);
  TypedData_Get_Struct(new_upload, ruby_curl_upload, &ruby_curl_upload_data_type, newrbcu);
  CURB_OBJ_WRITE(new_upload, &newrbcu->stream, rbcu->stream);
  newrbcu->offset = rbcu->offset;

  return new_upload;
}

/*
 * call-seq:
 *   easy.clone                                       => <easy clone>
 *   easy.dup                                         => <easy clone>
 *
 * Clone this Curl::Easy instance, creating a new instance.
 * This method duplicates the underlying CURL* handle.
 * A temporary multipart form attached during a request is not copied;
 * supply new PostFields to send a multipart request with the clone.
 */
static VALUE ruby_curl_easy_clone(VALUE self) {
  ruby_curl_easy *rbce, *newrbce;
  VALUE clone;

  rbce = ruby_curl_easy_get_handle(self);

  /* Wrap first so any native resources attached below are reclaimed by GC if a
   * later duplication step raises. */
  clone = TypedData_Make_Struct(rb_obj_class(self), ruby_curl_easy, &ruby_curl_easy_data_type, newrbce);
  /* Copy scalar configuration, then immediately clear all owned pointers and
   * Ruby references before invoking any operation that can raise or GC. */
  memcpy(newrbce, rbce, sizeof(ruby_curl_easy));
  newrbce->curl = NULL;
  CURB_OBJ_WRITE(clone, &newrbce->self, clone);
  newrbce->opts = Qnil;
  newrbce->multi = Qnil;
  newrbce->attached_multi = NULL;
  newrbce->callback_error = Qnil;
#ifndef HAVE_CURLOPT_COPYPOSTFIELDS
  CURB_OBJ_WRITTEN(clone, Qundef, newrbce->borrowed_post_body);
#endif
  newrbce->callback_active = 0;
  newrbce->setup_active = 0;
  newrbce->native_active = 0;
  newrbce->multipart_building = 0;
  newrbce->multipart_form_active = 0;
  newrbce->unsafe_destination_blocked = 0;
  memset(newrbce->unsafe_destination_error, 0, CURL_ERROR_SIZE);
  newrbce->curl_headers = NULL;
  newrbce->curl_proxy_headers = NULL;
  newrbce->curl_ftp_commands = NULL;
  newrbce->curl_resolve = NULL;
  newrbce->curl_connect_to = NULL;
  newrbce->network_allowed_cidr_rules = NULL;
  newrbce->network_allowed_cidr_rule_count = 0;
  newrbce->network_allowed_cidr_rules_set = 0;
  newrbce->network_allowed_hosts = NULL;
  newrbce->network_allowed_host_count = 0;
  newrbce->network_allowed_hosts_set = 0;
  newrbce->safety_mutation_seq++;
  newrbce->safety_policy_version++;
  newrbce->body_buf.data = NULL;
  newrbce->body_buf.len = 0;
  newrbce->body_buf.cap = 0;
  newrbce->header_buf.data = NULL;
  newrbce->header_buf.len = 0;
  newrbce->header_buf.cap = 0;
  newrbce->gc_accounted_bytes = 0;
  newrbce->body_buf_active = 0;
  newrbce->header_buf_active = 0;
  newrbce->body_materialized = 0;
  newrbce->header_materialized = 0;
  newrbce->body_ruby_fallback = 0;
  newrbce->header_ruby_fallback = 0;
  newrbce->body_limit_exceeded = 0;
  newrbce->buf_oom = 0;
  newrbce->multi_counted_ruby_io_callbacks = 0;
  newrbce->inherited_multi_attached = 0;
  newrbce->stderr_file = NULL;

  /* now deep copy */
  newrbce->curl = curl_easy_duphandle(rbce->curl);
  if (!newrbce->curl) {
    rb_raise(rb_eNoMemError, "Failed to duplicate Curl::Easy handle");
  }

  /* Detach borrowed pointers copied by curl_easy_duphandle before anything can
   * raise, so cleanup of newrbce->curl can never touch rbce's resources. */
  curl_easy_setopt(newrbce->curl, CURLOPT_ERRORBUFFER, newrbce->err_buf);
  curl_easy_setopt(newrbce->curl, CURLOPT_PRIVATE, (void *)newrbce);
  curl_easy_setopt(newrbce->curl, CURLOPT_WRITEDATA, newrbce);
  curl_easy_setopt(newrbce->curl, CURLOPT_HEADERDATA, newrbce);
  curl_easy_setopt(newrbce->curl, CURLOPT_DEBUGDATA, newrbce);
#ifdef HAVE_CURLOPT_XFERINFOFUNCTION
  curl_easy_setopt(newrbce->curl, CURLOPT_XFERINFODATA, newrbce);
#else
  curl_easy_setopt(newrbce->curl, CURLOPT_PROGRESSDATA, newrbce);
#endif
#ifdef CURB_HAVE_OPENSOCKET_NETWORK_POLICY
  curl_easy_setopt(newrbce->curl, CURLOPT_OPENSOCKETFUNCTION, NULL);
  curl_easy_setopt(newrbce->curl, CURLOPT_OPENSOCKETDATA, NULL);
#endif
#ifdef CURB_HAVE_PREREQ_HOST_POLICY
  curl_easy_setopt(newrbce->curl, CURLOPT_PREREQFUNCTION, NULL);
  curl_easy_setopt(newrbce->curl, CURLOPT_PREREQDATA, NULL);
#endif
  if (rbce->stderr_file) {
    curl_easy_setopt(newrbce->curl, CURLOPT_STDERR, NULL);
  }
  if (rbce->curl_headers) curl_easy_setopt(newrbce->curl, CURLOPT_HTTPHEADER, NULL);
#ifdef HAVE_CURLOPT_PROXYHEADER
  if (rbce->curl_proxy_headers) curl_easy_setopt(newrbce->curl, CURLOPT_PROXYHEADER, NULL);
#endif
  if (rbce->curl_ftp_commands) curl_easy_setopt(newrbce->curl, CURLOPT_QUOTE, NULL);
#ifdef HAVE_CURLOPT_RESOLVE
  if (rbce->curl_resolve) curl_easy_setopt(newrbce->curl, CURLOPT_RESOLVE, NULL);
#endif
#ifdef HAVE_CURLOPT_CONNECT_TO
  if (rbce->curl_connect_to) curl_easy_setopt(newrbce->curl, CURLOPT_CONNECT_TO, NULL);
#endif

  /* duphandle borrows HTTPPOST, whose form is freed when the original
   * perform unwinds. Only reset it when attached: setting HTTPPOST also
   * changes request options and must not affect ordinary POST/upload clones. */
  if (rbce->multipart_form_active) {
    CURLcode ecode = curl_easy_setopt(newrbce->curl, CURLOPT_HTTPPOST, NULL);
    if (ecode != CURLE_OK) {
      raise_curl_easy_error_exception(ecode);
    }
  }

  /* duphandle copied the original's CURLOPT_STDERR pointer; give the clone
   * its own stream so neither handle can outlive the other's. */
  if (rbce->stderr_file) {
    newrbce->stderr_file = ruby_curl_easy_dup_stderr_file(fileno(rbce->stderr_file));
    curl_easy_setopt(newrbce->curl, CURLOPT_STDERR, newrbce->stderr_file);
  }

  if (rbce->curl_headers) {
    newrbce->curl_headers = duplicate_curl_slist(rbce->curl_headers);
    curl_easy_setopt(newrbce->curl, CURLOPT_HTTPHEADER, newrbce->curl_headers);
  }
#ifdef HAVE_CURLOPT_PROXYHEADER
  if (rbce->curl_proxy_headers) {
    newrbce->curl_proxy_headers = duplicate_curl_slist(rbce->curl_proxy_headers);
    curl_easy_setopt(newrbce->curl, CURLOPT_PROXYHEADER, newrbce->curl_proxy_headers);
  }
#endif
  if (rbce->curl_ftp_commands) {
    newrbce->curl_ftp_commands = duplicate_curl_slist(rbce->curl_ftp_commands);
    curl_easy_setopt(newrbce->curl, CURLOPT_QUOTE, newrbce->curl_ftp_commands);
  }
#ifdef HAVE_CURLOPT_RESOLVE
  if (rbce->curl_resolve) {
    newrbce->curl_resolve = duplicate_curl_slist(rbce->curl_resolve);
    curl_easy_setopt(newrbce->curl, CURLOPT_RESOLVE, newrbce->curl_resolve);
  }
#endif
#ifdef HAVE_CURLOPT_CONNECT_TO
  if (rbce->curl_connect_to) {
    newrbce->curl_connect_to = duplicate_curl_slist(rbce->curl_connect_to);
    curl_easy_setopt(newrbce->curl, CURLOPT_CONNECT_TO, newrbce->curl_connect_to);
  }
#endif

  if (rbce->opts != Qnil) {
    CURB_OBJ_WRITE(clone, &newrbce->opts, rb_funcall(rbce->opts, idDup, 0));
  }

  /* Copy any un-materialized native response buffers so the clone preserves
   * body_str/header_str without mutating the source handle. */
  if (rbce->body_buf_active && !rbce->body_materialized) {
    newrbce->body_buf_active = 1;
    if (rbce->body_buf.len > 0 && rbce->body_buf.data) {
      newrbce->body_buf.data = (char *)malloc(rbce->body_buf.len);
      if (!newrbce->body_buf.data) {
        rb_raise(rb_eNoMemError, "Failed to duplicate response body buffer");
      }
      memcpy(newrbce->body_buf.data, rbce->body_buf.data, rbce->body_buf.len);
      newrbce->body_buf.len = rbce->body_buf.len;
      newrbce->body_buf.cap = rbce->body_buf.len;
    }
  }
  if (rbce->header_buf_active && !rbce->header_materialized) {
    newrbce->header_buf_active = 1;
    if (rbce->header_buf.len > 0 && rbce->header_buf.data) {
      newrbce->header_buf.data = (char *)malloc(rbce->header_buf.len);
      if (!newrbce->header_buf.data) {
        rb_raise(rb_eNoMemError, "Failed to duplicate response header buffer");
      }
      memcpy(newrbce->header_buf.data, rbce->header_buf.data, rbce->header_buf.len);
      newrbce->header_buf.len = rbce->header_buf.len;
      newrbce->header_buf.cap = rbce->header_buf.len;
    }
  }
  curb_easy_sync_gc_memory(newrbce);

  if (newrbce->opts != Qnil) {
    VALUE upload = rb_hash_aref(newrbce->opts, sym_upload);
    if (!NIL_P(upload)) {
      rb_hash_aset(newrbce->opts, sym_upload, duplicate_upload(upload));
      curl_easy_setopt(newrbce->curl, CURLOPT_READFUNCTION, (curl_read_callback)read_data_handler);
      curl_easy_setopt(newrbce->curl, CURLOPT_READDATA, newrbce);
#ifdef HAVE_CURLOPT_SEEKFUNCTION
      curl_easy_setopt(newrbce->curl, CURLOPT_SEEKFUNCTION, (curl_seek_callback)seek_data_handler);
#endif
#ifdef HAVE_CURLOPT_SEEKDATA
      curl_easy_setopt(newrbce->curl, CURLOPT_SEEKDATA, newrbce);
#endif
    }
  }

  RB_GC_GUARD(self);
  return clone;
}

/*
 * call-seq:
 *   easy.close                                      => nil
 *
 * Close the Curl::Easy instance. Any open connections are closed
 * The easy handle is reinitialized.  If a previous multi handle was
 * open it is set to nil and will be cleared after a GC.
 */
static VALUE ruby_curl_easy_close(VALUE self) {
  CURLcode ecode;
  ruby_curl_easy *rbce;

  rbce = ruby_curl_easy_get_handle(self);

  if (rbce->callback_active) {
    rb_raise(rb_eRuntimeError, "Cannot close an active curl handle within a callback");
  }

  if (rbce->native_active) {
    rb_raise(rb_eRuntimeError, "Cannot close an active curl handle during native operation");
  }

  ruby_curl_easy_check_idle(rbce);
  ruby_curl_easy_detach(self, rbce);

  ruby_curl_easy_free(rbce);

  /* reinit the handle */
  rbce->curl = curl_easy_init();
  if (!rbce->curl) {
    rb_raise(eCurlErrFailedInit, "Failed to initialize easy handle");
  }

  rbce->multi = Qnil;

  ruby_curl_easy_zero(self, rbce);
  CURB_OBJ_WRITE(self, &rbce->self, self);

  curb_easy_apply_thread_defaults(rbce);
  curl_easy_setopt(rbce->curl, CURLOPT_ERRORBUFFER, rbce->err_buf);

  /* give the new curl handle a reference back to the ruby object */
  ecode = curl_easy_setopt(rbce->curl, CURLOPT_PRIVATE, (void*)rbce);
  if (ecode != CURLE_OK) {
    raise_curl_easy_error_exception(ecode);
  }

  return Qnil;
}

/*
 * call-seq:
 *   easy.reset                                      => Hash
 *
 * Reset the Curl::Easy instance, clears out all settings.
 *
 * from http://curl.haxx.se/libcurl/c/curl_easy_reset.html
 * Re-initializes all options previously set on a specified CURL handle to the default values. This puts back the handle to the same state as it was in when it was just created with curl_easy_init(3).
 * It does not change the following information kept in the handle: live connections, the Session ID cache, the DNS cache, the cookies and shares.
 *
 * The return value contains all settings stored.
 */
static VALUE ruby_curl_easy_reset(VALUE self) {
  CURLcode ecode;
  ruby_curl_easy *rbce;
  VALUE opts_dup;
  rbce = ruby_curl_easy_get_handle(self);

  if (rbce->callback_active) {
    rb_raise(rb_eRuntimeError, "Cannot close an active curl handle within a callback");
  }

  if (rbce->native_active) {
    rb_raise(rb_eRuntimeError, "Cannot reset an active curl handle during native operation");
  }

  ruby_curl_easy_check_idle(rbce);
  ruby_curl_easy_detach(self, rbce);
  if (rbce->inherited_multi_attached) {
    CURL *fresh = curl_easy_init();
    if (!fresh) {
      rb_raise(eCurlErrFailedInit, "Failed to initialize easy handle");
    }
    rb_curl_multi_abandon_inherited_ptr(rbce->curl);
    rbce->curl = fresh;
    rbce->inherited_multi_attached = 0;
  }

  opts_dup = rb_funcall(rbce->opts, idDup, 0);
  if (rbce->body_buf_active && !rbce->body_materialized) {
    VALUE body_val = rb_str_new(rbce->body_buf.data ? rbce->body_buf.data : "", (long)rbce->body_buf.len);
    rb_hash_aset(opts_dup, sym_body_data, body_val);
  }
  if (rbce->header_buf_active && !rbce->header_materialized) {
    VALUE header_val = rb_str_new(rbce->header_buf.data ? rbce->header_buf.data : "", (long)rbce->header_buf.len);
    rb_hash_aset(opts_dup, sym_header_data, header_val);
  }
  if (rbce->max_body_bytes > 0) {
    rb_hash_aset(opts_dup, rb_easy_hkey("max_body_bytes"), LL2NUM(rbce->max_body_bytes));
  }

  ruby_curl_easy_cleanup(self, rbce);
  curb_clear_network_allowed_cidr_rules(rbce);
  curb_clear_network_allowed_hosts(rbce);
  curb_native_buf_free(&rbce->body_buf);
  curb_native_buf_free(&rbce->header_buf);
  curb_easy_sync_gc_memory(rbce);
  curl_easy_reset(rbce->curl);
  /* reset restored libcurl's default stderr, so ours is unused now. */
  ruby_curl_easy_close_stderr_file(rbce);
  ruby_curl_easy_zero(self, rbce);
  CURB_OBJ_WRITE(self, &rbce->self, self);

  curb_easy_apply_thread_defaults(rbce);
  curl_easy_setopt(rbce->curl, CURLOPT_ERRORBUFFER, &rbce->err_buf);

  /* reset clobbers the private setting, so reset it to self */
  ecode = curl_easy_setopt(rbce->curl, CURLOPT_PRIVATE, (void*)rbce);
  if (ecode != CURLE_OK) {
    raise_curl_easy_error_exception(ecode);
  }

  return opts_dup;
}


/* ================ OBJ ATTRIBUTES ==================*/

/*
 * call-seq:
 *   easy.url                                         => string
 *
 * Obtain the URL that will be used by subsequent calls to +perform+.
 */
static VALUE ruby_curl_easy_url_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, url);
}

/*
 * call-seq:
 *   easy.proxy_url                                   => string
 *
 * Obtain the HTTP Proxy URL that will be used by subsequent calls to +perform+.
 */
static VALUE ruby_curl_easy_proxy_url_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, proxy_url);
}

/*
 * call-seq:
 *   easy.headers = "Header: val"                              => "Header: val"
 *   easy.headers = {"Header" => "val" ..., "Header" => "val"} => {"Header: val", ...}
 *   easy.headers = ["Header: val" ..., "Header: val"]         => ["Header: val", ...]
 *
 * Set custom HTTP headers for following requests. This can be used to add
 * custom headers, or override standard headers used by libcurl. It defaults to a
 * Hash.
 *
 * For example to set a standard or custom header:
 *
 *    easy.headers["MyHeader"] = "myval"
 *
 * To remove a standard header (this is useful when removing libcurls default
 * 'Expect: 100-Continue' header when using HTTP form posts):
 *
 *    easy.headers["Expect"] = ''
 *
 * Anything passed to libcurl as a header will be converted to a string during
 * the perform step.
 */
static VALUE ruby_curl_easy_headers_set(VALUE self, VALUE headers) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, headers);
}

static VALUE ruby_curl_easy_proxy_headers_set(VALUE self, VALUE proxy_headers) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, proxy_headers);
}

/*
 * call-seq:
 *   easy.headers                                     => Hash, Array or Str
 *
 * Obtain the custom HTTP headers for following requests.
 */
static VALUE ruby_curl_easy_headers_get(VALUE self) {
  ruby_curl_easy *rbce;
  VALUE headers;
  rbce = ruby_curl_easy_get_handle(self);
  headers = rb_easy_get("headers");//rb_hash_aref(rbce->opts, rb_intern("headers"));
  if (headers == Qnil) { headers = rb_easy_set("headers", rb_hash_new()); }
  return headers;
}

/*
 * call-seq:
 *   easy.proxy_headers = "Header: val"                              => "Header: val"
 *   easy.proxy_headers = {"Header" => "val" ..., "Header" => "val"} => {"Header: val", ...}
 *   easy.proxy_headers = ["Header: val" ..., "Header: val"]         => ["Header: val", ...]
 *
 *
 * For example to set a standard or custom header:
 *
 *    easy.proxy_headers["MyHeader"] = "myval"
 *
 * To remove a standard header (this is useful when removing libcurls default
 * 'Expect: 100-Continue' header when using HTTP form posts):
 *
 *    easy.proxy_headers["Expect"] = ''
 *
 * Anything passed to libcurl as a header will be converted to a string during
 * the perform step.
 */

/*
 * call-seq:
 *   easy.proxy_headers                                     => Hash, Array or Str
 *
 * Obtain the custom HTTP proxy_headers for following requests.
 */
static VALUE ruby_curl_easy_proxy_headers_get(VALUE self) {
  ruby_curl_easy *rbce;
  VALUE proxy_headers;
  rbce = ruby_curl_easy_get_handle(self);
  proxy_headers = rb_easy_get("proxy_headers");//rb_hash_aref(rbce->opts, rb_intern("proxy_headers"));
  if (proxy_headers == Qnil) { proxy_headers = rb_easy_set("proxy_headers", rb_hash_new()); }
  return proxy_headers;
}

/*
 * call-seq:
 *   easy.interface                                   => string
 *
 * Obtain the interface name that is used as the outgoing network interface.
 * The name can be an interface name, an IP address or a host name.
 */
static VALUE ruby_curl_easy_interface_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, interface_hm);
}

/*
 * call-seq:
 *   easy.userpwd                                     => string
 *
 * Obtain the username/password string that will be used for subsequent
 * calls to +perform+.
 */
static VALUE ruby_curl_easy_userpwd_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, userpwd);
}

/*
 * call-seq:
 *   easy.proxypwd                                    => string
 *
 * Obtain the username/password string that will be used for proxy
 * connection during subsequent calls to +perform+. The supplied string
 * should have the form "username:password"
 */
static VALUE ruby_curl_easy_proxypwd_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, proxypwd);
}

/*
 * call-seq:
 *   easy.cookies                                     => "name1=content1; name2=content2;"
 *
 * Obtain the manually set Cookie header string for this Curl::Easy instance.
 *
 * Notes:
 * - This corresponds to libcurl's CURLOPT_COOKIE and only affects the outgoing
 *   Cookie request header. It does NOT modify the internal libcurl cookie engine
 *   that stores cookies received via Set-Cookie.
 * - To inspect or modify cookies stored in the cookie engine, use
 *   +easy.cookielist+ (getter) and +easy.cookielist=+ or +easy.set(:cookielist, ...)+ (setter).
 * - To clear a previously set manual Cookie header, assign an empty string.
 *   Assigning +nil+ currently has no effect.
 */
static VALUE ruby_curl_easy_cookies_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, cookies);
}

/*
 * call-seq:
 *   easy.cookiefile                                  => string
 *
 * Obtain the cookiefile path for this Curl::Easy instance (used to load cookies when the
 * cookie engine is enabled).
 */
static VALUE ruby_curl_easy_cookiefile_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, cookiefile);
}

/*
 * call-seq:
 *   easy.cookiejar                                   => string
 *
 * Obtain the cookiejar path for this Curl::Easy instance (used to persist cookies when the
 * cookie engine is enabled).
 */
static VALUE ruby_curl_easy_cookiejar_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, cookiejar);
}

/*
 * call-seq:
 *   easy.cert = string                               => ""
 *
 * Set a cert file to use for this Curl::Easy instance. This file
 * will be used to validate SSL connections.
 *
 */
static VALUE ruby_curl_easy_cert_set(VALUE self, VALUE cert) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, cert);
}

/*
 * call-seq:
 *   easy.cert                                        => string
 *
 * Obtain the cert file to use for this Curl::Easy instance.
 */
static VALUE ruby_curl_easy_cert_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, cert);
}

/*
 * call-seq:
 *   easy.cert_key = "cert_key.file"                  => ""
 *
 * Set a cert key to use for this Curl::Easy instance. This file
 * will be used to validate SSL certificates.
 *
 */
static VALUE ruby_curl_easy_cert_key_set(VALUE self, VALUE cert_key) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, cert_key);
}

/*
 * call-seq:
 *   easy.cert_key                                    => "cert_key.file"
 *
 * Obtain the cert key file to use for this Curl::Easy instance.
 */
static VALUE ruby_curl_easy_cert_key_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, cert_key);
}

/*
 * call-seq:
 *   easy.cacert = string                             => ""
 *
 * Set a cacert bundle to use for this Curl::Easy instance. This file
 * will be used to validate SSL certificates.
 *
 */
static VALUE ruby_curl_easy_cacert_set(VALUE self, VALUE cacert) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, cacert);
}

/*
 * call-seq:
 *   easy.cacert                                      => string
 *
 * Obtain the cacert file to use for this Curl::Easy instance.
 */
static VALUE ruby_curl_easy_cacert_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, cacert);
}

/*
 * call-seq:
 *   easy.certpassword = string                       => ""
 *
 * Set a password used to open the specified cert
 */
static VALUE ruby_curl_easy_certpassword_set(VALUE self, VALUE certpassword) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, certpassword);
}

/*
 * call-seq:
 *   easy.certtype = "PEM|DER"                        => ""
 *
 * Set a cert type to use for this Curl::Easy instance.
 * Default is PEM
 *
 */
static VALUE ruby_curl_easy_certtype_set(VALUE self, VALUE certtype) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, certtype);
}

/*
 * call-seq:
 *   easy.certtype                                    => string
 *
 * Obtain the cert type used for this Curl::Easy instance
 */
static VALUE ruby_curl_easy_certtype_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, certtype);
}

/*
 * call-seq:
 *   easy.encoding = string                           => string
 *
 * Set the accepted encoding types, curl will handle all of the decompression
 *
 */
static VALUE ruby_curl_easy_encoding_set(VALUE self, VALUE encoding) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, encoding);
}
/*
 * call-seq:
 *   easy.encoding                                    => string
 *
 * Get the set encoding types
 *
*/
static VALUE ruby_curl_easy_encoding_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, encoding);
}

/*
 * call-seq:
 *   easy.useragent = "Ruby/Curb"                     => ""
 *
 * Set the user agent string for this Curl::Easy instance
 *
 */
static VALUE ruby_curl_easy_useragent_set(VALUE self, VALUE useragent) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, useragent);
}

/*
 * call-seq:
 *   easy.useragent                                  => "Ruby/Curb"
 *
 * Obtain the user agent string used for this Curl::Easy instance
 */
static VALUE ruby_curl_easy_useragent_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, useragent);
}

/*
 * call-seq:
 *   easy.post_body = "some=form%20data&to=send"      => string or nil
 *
 * Sets the POST body of this Curl::Easy instance.  This is expected to be
 * URL encoded; no additional processing or encoding is done on the string.
 * The content-type header will be set to application/x-www-form-urlencoded.
 *
 * This is handy if you want to perform a POST against a Curl::Multi instance.
 */
struct post_body_set_args {
  VALUE self;
  VALUE post_body;
  int force_http_get_on_nil;
};

static void clear_postfields(ruby_curl_easy *rbce) {
  curl_easy_setopt(rbce->curl, CURLOPT_POSTFIELDS, NULL);
  curl_easy_setopt(rbce->curl, CURLOPT_POSTFIELDSIZE, 0L);
#ifndef HAVE_CURLOPT_COPYPOSTFIELDS
  rbce->borrowed_post_body = Qnil;
#endif
}

static VALUE ruby_curl_easy_post_body_set_with_mode_body(VALUE argp) {
  struct post_body_set_args *args = (struct post_body_set_args *)argp;
  VALUE self = args->self;
  VALUE post_body = args->post_body;
  int force_http_get_on_nil = args->force_http_get_on_nil;
  ruby_curl_easy *rbce;
  CURL *curl;

  VALUE body_str;
  VALUE retained_body_str;
  VALUE transfer_body;
  CURLcode result;

  rbce = ruby_curl_easy_get_idle_handle(self);

  curl = rbce->curl;

  if ( post_body == Qnil ) {
    clear_postfields(rbce);
    rb_easy_del("postdata_buffer");
    if (force_http_get_on_nil) {
      curl_easy_setopt(curl, CURLOPT_HTTPGET, 1);
    }

  } else {
    if (rb_type(post_body) == T_STRING) {
      body_str = post_body;
    }
    else if (rb_respond_to(post_body, rb_intern("to_s"))) {
      body_str = rb_funcall(post_body, rb_intern("to_s"), 0);
    }
    else {
      rb_raise(rb_eRuntimeError, "post data must respond_to .to_s");
    }

    StringValue(body_str);

    retained_body_str = rb_str_dup(body_str);
#ifdef HAVE_CURLOPT_COPYPOSTFIELDS
    transfer_body = retained_body_str;
#else
    /* libcurl borrows this pointer. Neither the source nor the mutable
     * post_body getter can own the bytes. Pin the private copy in mark. */
    transfer_body = rb_str_tmp_new(RSTRING_LEN(retained_body_str));
    memcpy(RSTRING_PTR(transfer_body), RSTRING_PTR(retained_body_str), RSTRING_LEN(transfer_body));
#endif
    rb_easy_set("postdata_buffer", retained_body_str);

    result = curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, RSTRING_LEN(transfer_body));
    if (result == CURLE_OK) {
#ifdef HAVE_CURLOPT_COPYPOSTFIELDS
      result = curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, RSTRING_PTR(transfer_body));
#else
      result = curl_easy_setopt(curl, CURLOPT_POSTFIELDS, RSTRING_PTR(transfer_body));
      CURB_OBJ_WRITE(self, &rbce->borrowed_post_body, transfer_body);
#endif
    }
    if (result != CURLE_OK) {
      clear_postfields(rbce);
      rb_easy_del("postdata_buffer");
      raise_curl_easy_error_exception(result);
    }
    return post_body;
  }

  return Qnil;
}

static VALUE ruby_curl_easy_post_body_set_with_mode(VALUE self, VALUE post_body, int force_http_get_on_nil) {
  ruby_curl_easy *rbce;
  struct post_body_set_args args = { self, post_body, force_http_get_on_nil };

  rbce = ruby_curl_easy_get_handle(self);
  ruby_curl_easy_enter_native(rbce);

  return rb_ensure(ruby_curl_easy_post_body_set_with_mode_body, (VALUE)&args,
                   ruby_curl_easy_leave_native, (VALUE)rbce);
}

static VALUE ruby_curl_easy_post_body_set(VALUE self, VALUE post_body) {
  return ruby_curl_easy_post_body_set_with_mode(self, post_body, 1);
}

/*
 * call-seq:
 *   easy.post_body                                  => string or nil
 *
 * Obtain the POST body used in this Curl::Easy instance.
 */
static VALUE ruby_curl_easy_post_body_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, postdata_buffer);
}

/*
 * call-seq:
 *   easy.put_data = data                             => ""
 *
 * Points this Curl::Easy instance to data to be uploaded via PUT.  This
 * sets the request to a PUT type request - useful if you want to PUT via
 * a multi handle.
 */
static VALUE ruby_curl_easy_put_data_set(VALUE self, VALUE data) {
  ruby_curl_easy *rbce;
  CURL *curl;
  VALUE upload;
  VALUE upload_stream = data;
  VALUE headers;
  VALUE infile_size = Qnil;

  rbce = ruby_curl_easy_get_idle_handle(self);

  /*
   * Validate and prepare Ruby-visible state before mutating the CURL handle.
   * Several branches below can raise (header type, stat, size, to_s).
   */
  if (!rb_easy_nil("headers") && !rb_easy_type_check("headers", T_HASH)) {
    rb_raise(rb_eRuntimeError, "Must set headers as a HASH to modify the headers in an PUT request");
  }

  if (!NIL_P(data) && !rb_respond_to(data, idRead)) {
    if (rb_respond_to(data, idToS)) {
      upload_stream = rb_obj_as_string(data);
    } else {
      rb_raise(rb_eRuntimeError, "PUT data must respond to read or to_s");
    }
  }

  headers = rb_hash_aref(rbce->opts, sym_headers);
  if( headers == Qnil ) {
    headers = rb_hash_new();
  }

  if (!NIL_P(data) && rb_respond_to(data, idRead)) {
    VALUE stat = Qnil;
    VALUE content_length = rb_hash_aref(headers, str_content_length);
    if (rb_respond_to(data, idStat)) {
      stat = rb_funcall(data, idStat, 0);
    }
    if (!NIL_P(stat) && stat != Qfalse && NIL_P(content_length)) {
      VALUE size;
      if (rb_hash_aref(headers, str_expect) == Qnil) {
        rb_hash_aset(headers, str_expect, rb_str_new("", 0));
      }
      size = rb_funcall(stat, idSize, 0);
      infile_size = size;
    }
    else if (NIL_P(content_length) && rb_hash_aref(headers, str_transfer_encoding) == Qnil) {
      rb_hash_aset(headers, str_transfer_encoding, rb_str_new("chunked", 7));
    }
    else if (RTEST(content_length)) {
      VALUE size = rb_funcall(content_length, idToI, 0);
      infile_size = size;
    }
  }
  else if (!NIL_P(data) && rb_respond_to(data, idToS)) {
    infile_size = LONG2NUM(RSTRING_LEN(upload_stream));
    if( rb_hash_aref(headers, str_expect) == Qnil ) {
      rb_hash_aset(headers, str_expect, rb_str_new("", 0));
    }
  }
  else if (NIL_P(data)) {
    /* Preserve legacy nil handling: configure an upload with no payload. */
  }
  else {
    rb_raise(rb_eRuntimeError, "PUT data must respond to read or to_s");
  }
  rb_easy_set("headers",headers);

  upload = ruby_curl_upload_new(cCurlUpload);
  ruby_curl_upload_stream_set(upload, upload_stream);

  curl = rbce->curl;
  rb_easy_set("upload", upload); /* keep the upload object alive as long as
                                    the easy handle is active or until the upload
                                    is complete or terminated... */

  curl_easy_setopt(curl, CURLOPT_NOBODY, 0);
  curl_easy_setopt(curl, CURLOPT_POST, 0);
  clear_postfields(rbce);
  curl_easy_setopt(curl, CURLOPT_UPLOAD, 1);
  curl_easy_setopt(curl, CURLOPT_READFUNCTION, (curl_read_callback)read_data_handler);
#ifdef HAVE_CURLOPT_SEEKFUNCTION
  curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, (curl_seek_callback)seek_data_handler);
#endif
  curl_easy_setopt(curl, CURLOPT_READDATA, rbce);
#ifdef HAVE_CURLOPT_SEEKDATA
  curl_easy_setopt(curl, CURLOPT_SEEKDATA, rbce);
#endif
  rbce->has_ruby_io_callbacks = 1;
  if (rbce->attached_multi) {
    rb_curl_multi_sync_easy_callbacks((ruby_curl_multi *)rbce->attached_multi, rbce);
  }

  if (!NIL_P(infile_size)) {
#ifdef HAVE_CURLOPT_INFILESIZE_LARGE
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)NUM2LL(infile_size));
#else
    curl_easy_setopt(curl, CURLOPT_INFILESIZE, NUM2LONG(infile_size));
#endif
  } else {
#ifdef HAVE_CURLOPT_INFILESIZE_LARGE
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)-1);
#else
    curl_easy_setopt(curl, CURLOPT_INFILESIZE, -1L);
#endif
  }

  // if we made it this far, all should be well.
  return data;
}

/*
 * call-seq:
 *   easy.ftp_commands = ["CWD /", "MKD directory"]   => ["CWD /", ...]
 *
 * Explicitly sets the list of commands to execute on the FTP server when calling perform.
 *
 * NOTE:
 * - This maps to libcurl CURLOPT_QUOTE; it sends commands on the control connection.
 * - Do not include data-transfer commands like LIST/NLST/RETR/STOR here. libcurl does not
 *   parse PASV/EPSV replies from QUOTE commands and will not establish the required data
 *   connection. For directory listings, set CURLOPT_DIRLISTONLY (via `easy.set(:dirlistonly, true)`)
 *   and request an FTP directory URL (e.g. "ftp://host/path/") so libcurl manages PASV/EPSV
 *   and the data connection for you.
 */
static VALUE ruby_curl_easy_ftp_commands_set(VALUE self, VALUE ftp_commands) {
  CURB_OBJECT_HSETTER(ruby_curl_easy, ftp_commands);
}

/*
 * call-seq:
 *   easy.ftp_commands                                => array or nil
 */
static VALUE ruby_curl_easy_ftp_commands_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, ftp_commands);
}

/*
 * call-seq:
 *   easy.resolve = [ "example.com:80:127.0.0.1" ]   => [ "example.com:80:127.0.0.1" ]
 *
 * Set the resolve list to statically resolve hostnames to IP addresses,
 * bypassing DNS for matching hostname/port combinations.
 */
static VALUE ruby_curl_easy_resolve_set(VALUE self, VALUE resolve) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  rb_hash_aset(ptr->opts, sym_resolve, resolve);
  ptr->safety_mutation_seq++;
  return resolve;
}

/*
 * call-seq:
 *   easy.resolve                                => array or nil
 */
static VALUE ruby_curl_easy_resolve_get(VALUE self) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  return rb_hash_aref(ptr->opts, sym_resolve);
}

/*
 * call-seq:
 *   easy.connect_to = [ "example.com:80:127.0.0.1:80" ]   => [ "example.com:80:127.0.0.1:80" ]
 *
 * Set the connect-to list to redirect matching request host/port pairs to
 * alternate connection host/port pairs.
 */
static VALUE ruby_curl_easy_connect_to_set(VALUE self, VALUE connect_to) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  rb_hash_aset(ptr->opts, sym_connect_to, connect_to);
  ptr->safety_mutation_seq++;
  return connect_to;
}

/*
 * call-seq:
 *   easy.connect_to                                => array or nil
 */
static VALUE ruby_curl_easy_connect_to_get(VALUE self) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  return rb_hash_aref(ptr->opts, sym_connect_to);
}

/*
 * call-seq:
 *   easy.doh_url = "https://dns.example/dns-query"       => "https://dns.example/dns-query"
 *
 * Set the DNS-over-HTTPS URL to use for resolving hostnames.
 */
static VALUE ruby_curl_easy_doh_url_set(VALUE self, VALUE doh_url) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  rb_hash_aset(ptr->opts, sym_doh_url, doh_url);
  ptr->safety_mutation_seq++;
  return doh_url;
}

/*
 * call-seq:
 *   easy.doh_url                                => string or nil
 */
static VALUE ruby_curl_easy_doh_url_get(VALUE self) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  return rb_hash_aref(ptr->opts, sym_doh_url);
}

#ifdef HAVE_CURLOPT_DNS_SERVERS
/*
 * call-seq:
 *   easy.dns_servers                                => string or nil
 */
static VALUE ruby_curl_easy_dns_servers_get(VALUE self) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  return rb_hash_aref(ptr->opts, sym_dns_servers);
}
#endif

static VALUE ruby_curl_easy_allow_unix_socket_set(VALUE self, VALUE allow) {
  ruby_curl_easy *rbce;
  char next;

  rbce = ruby_curl_easy_get_handle(self);
  next = RTEST(allow) ? 1 : 0;
  if (rbce->allow_unix_socket != next) {
    rbce->allow_unix_socket = next;
    rbce->safety_mutation_seq++;
  }

  return allow;
}

static VALUE ruby_curl_easy_allow_proxy_set(VALUE self, VALUE allow) {
  ruby_curl_easy *rbce;
  char next;

  rbce = ruby_curl_easy_get_handle(self);
  next = RTEST(allow) ? 1 : 0;
  if (rbce->allow_proxy != next) {
    rbce->allow_proxy = next;
    rbce->safety_mutation_seq++;
  }

  return allow;
}

/*
 * call-seq:
 *   easy.allowed_cidrs = ["203.0.113.0/24"]          => ["203.0.113.0/24"]
 *
 * Set resolved-peer CIDR ranges that are allowed when network_policy is :public.
 * Private/local unsafe ranges are still blocked before this allowlist is
 * evaluated.
 */
static VALUE ruby_curl_easy_allowed_cidrs_set(VALUE self, VALUE cidrs) {
  ruby_curl_easy *rbce;
  VALUE normalized;

  rbce = ruby_curl_easy_get_handle(self);
  normalized = curb_normalize_cidr_list(cidrs);
  rb_hash_aset(rbce->opts, sym_allowed_cidrs, normalized);
  if (rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC) {
    curb_prepare_network_allowed_cidr_rules(rbce);
  } else {
    curb_clear_network_allowed_cidr_rules(rbce);
  }
  rbce->safety_mutation_seq++;
  rbce->safety_policy_version++;

  return curb_dup_string_array(normalized);
}

/* Internal fast path for SafetyConfig's already-normalized frozen CIDR array. */
static VALUE ruby_curl_easy_apply_normalized_allowed_cidrs_set(VALUE self, VALUE cidrs) {
  ruby_curl_easy *rbce;
  VALUE existing;

  rbce = ruby_curl_easy_get_handle(self);
  existing = rb_hash_aref(rbce->opts, sym_allowed_cidrs);
  if (existing == cidrs && !NIL_P(cidrs)) {
    if (rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC && !rbce->network_allowed_cidr_rules_set) {
      curb_prepare_network_allowed_cidr_rules(rbce);
    }
    return cidrs;
  }

  if (NIL_P(cidrs) || !RB_TYPE_P(cidrs, T_ARRAY) || !OBJ_FROZEN(cidrs)) {
    return ruby_curl_easy_allowed_cidrs_set(self, cidrs);
  }

  rb_hash_aset(rbce->opts, sym_allowed_cidrs, cidrs);
  if (rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC) {
    curb_prepare_network_allowed_cidr_rules(rbce);
  } else {
    curb_clear_network_allowed_cidr_rules(rbce);
  }
  rbce->safety_mutation_seq++;
  rbce->safety_policy_version++;

  return cidrs;
}

/*
 * call-seq:
 *   easy.allowed_cidrs                                => array or nil
 */
static VALUE ruby_curl_easy_allowed_cidrs_get(VALUE self) {
  ruby_curl_easy *rbce;
  VALUE cidrs;

  rbce = ruby_curl_easy_get_handle(self);
  cidrs = rb_hash_aref(rbce->opts, sym_allowed_cidrs);

  return curb_dup_string_array(cidrs);
}

/*
 * call-seq:
 *   easy.allowed_hosts = ["api.example.com"]          => ["api.example.com"]
 *
 * Set URL hosts allowed for this handle. When libcurl supports
 * CURLOPT_PREREQFUNCTION, this is checked before each request, including
 * followed redirects.
 */
static VALUE ruby_curl_easy_allowed_hosts_set(VALUE self, VALUE hosts) {
  ruby_curl_easy *rbce;
  VALUE normalized;

  rbce = ruby_curl_easy_get_handle(self);
  normalized = curb_normalize_host_list(hosts);
  rb_hash_aset(rbce->opts, sym_allowed_hosts, normalized);
  curb_prepare_network_allowed_hosts(rbce);
  rbce->safety_mutation_seq++;
  rbce->safety_policy_version++;

  return curb_dup_string_array(normalized);
}

/* Internal fast path for SafetyConfig's already-normalized frozen host array. */
static VALUE ruby_curl_easy_apply_normalized_allowed_hosts_set(VALUE self, VALUE hosts) {
  ruby_curl_easy *rbce;
  VALUE existing;

  rbce = ruby_curl_easy_get_handle(self);
  existing = rb_hash_aref(rbce->opts, sym_allowed_hosts);
  if (existing == hosts && !NIL_P(hosts)) {
    if (!rbce->network_allowed_hosts_set) {
      curb_prepare_network_allowed_hosts(rbce);
    }
    return hosts;
  }

  if (NIL_P(hosts) || !RB_TYPE_P(hosts, T_ARRAY) || !OBJ_FROZEN(hosts)) {
    return ruby_curl_easy_allowed_hosts_set(self, hosts);
  }

  rb_hash_aset(rbce->opts, sym_allowed_hosts, hosts);
  curb_prepare_network_allowed_hosts(rbce);
  rbce->safety_mutation_seq++;
  rbce->safety_policy_version++;

  return hosts;
}

static VALUE ruby_curl_easy_safety_mutation_seq_get(VALUE self) {
  ruby_curl_easy *rbce;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  return ULONG2NUM(rbce->safety_mutation_seq);
}

static VALUE ruby_curl_easy_safety_policy_version_get(VALUE self) {
  ruby_curl_easy *rbce;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  return ULONG2NUM(rbce->safety_policy_version);
}

/*
 * call-seq:
 *   easy.allowed_hosts                                => array or nil
 */
static VALUE ruby_curl_easy_allowed_hosts_get(VALUE self) {
  ruby_curl_easy *rbce;
  VALUE hosts;

  rbce = ruby_curl_easy_get_handle(self);
  hosts = rb_hash_aref(rbce->opts, sym_allowed_hosts);

  return curb_dup_string_array(hosts);
}

/* ================== IMMED ATTRS ==================*/

/*
 * call-seq:
 *   easy.local_port = fixnum or nil                  => fixnum or nil
 *
 * Set the local port that will be used for the following +perform+ calls.
 *
 * Passing +nil+ will return to the default behaviour (no local port
 * preference).
 *
 * This option is ignored if compiled against libcurl < 7.15.2.
 */
static VALUE ruby_curl_easy_local_port_set(VALUE self, VALUE local_port) {
  CURB_IMMED_PORT_SETTER(ruby_curl_easy, local_port, "port");
}

/*
 * call-seq:
 *   easy.local_port                                  => fixnum or nil
 *
 * Obtain the local port that will be used for the following +perform+ calls.
 *
 * This option is ignored if compiled against libcurl < 7.15.2.
 */
static VALUE ruby_curl_easy_local_port_get(VALUE self) {
  CURB_IMMED_PORT_GETTER(ruby_curl_easy, local_port);
}

/*
 * call-seq:
 *   easy.local_port_range = fixnum or nil            => fixnum or nil
 *
 * Set the local port range that will be used for the following +perform+
 * calls. This is a number (between 0 and 65535) that determines how far
 * libcurl may deviate from the supplied +local_port+ in order to find
 * an available port.
 *
 * If you set +local_port+ it's also recommended that you set this, since
 * it is fairly likely that your specified port will be unavailable.
 *
 * This option is ignored if compiled against libcurl < 7.15.2.
 */
static VALUE ruby_curl_easy_local_port_range_set(VALUE self, VALUE local_port_range) {
  CURB_IMMED_PORT_SETTER(ruby_curl_easy, local_port_range, "port range");
}

/*
 * call-seq:
 *   easy.local_port_range                            => fixnum or nil
 *
 * Obtain the local port range that will be used for the following +perform+
 * calls.
 *
 * This option is ignored if compiled against libcurl < 7.15.2.
 */
static VALUE ruby_curl_easy_local_port_range_get(VALUE self) {
  CURB_IMMED_PORT_GETTER(ruby_curl_easy, local_port_range);
}

/*
 * call-seq:
 *   easy.proxy_port = fixnum or nil                  => fixnum or nil
 *
 * Set the proxy port that will be used for the following +perform+ calls.
 */
static VALUE ruby_curl_easy_proxy_port_set(VALUE self, VALUE proxy_port) {
  CURB_IMMED_PORT_SETTER(ruby_curl_easy, proxy_port, "port");
}

/*
 * call-seq:
 *   easy.proxy_port                                  => fixnum or nil
 *
 * Obtain the proxy port that will be used for the following +perform+ calls.
 */
static VALUE ruby_curl_easy_proxy_port_get(VALUE self) {
  CURB_IMMED_PORT_GETTER(ruby_curl_easy, proxy_port);
}

/*
 * call-seq:
 *   easy.proxy_type = fixnum or nil                  => fixnum or nil
 *
 * Set the proxy type that will be used for the following +perform+ calls.
 * This should be one of the Curl::CURLPROXY constants.
 */
static VALUE ruby_curl_easy_proxy_type_set(VALUE self, VALUE proxy_type) {
  CURB_IMMED_SETTER(ruby_curl_easy, proxy_type, -1);
}

/*
 * call-seq:
 *   easy.proxy_type                                  => fixnum or nil
 *
 * Obtain the proxy type that will be used for the following +perform+ calls.
 */
static VALUE ruby_curl_easy_proxy_type_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, proxy_type, -1);
}

#if defined(HAVE_CURLAUTH_DIGEST_IE)
#define CURL_HTTPAUTH_STR_TO_NUM(node) \
  (!strncmp("basic",node,5)) ? CURLAUTH_BASIC : \
  (!strncmp("digest_ie",node,9)) ? CURLAUTH_DIGEST_IE : \
  (!strncmp("digest",node,6)) ? CURLAUTH_DIGEST : \
  (!strncmp("gssnegotiate",node,12)) ? CURLAUTH_GSSNEGOTIATE : \
  (!strncmp("ntlm",node,4)) ? CURLAUTH_NTLM : \
  (!strncmp("anysafe",node,7)) ? CURLAUTH_ANYSAFE : \
  (!strncmp("any",node,3)) ? CURLAUTH_ANY : 0
#else
#define CURL_HTTPAUTH_STR_TO_NUM(node) \
  (!strncmp("basic",node,5)) ? CURLAUTH_BASIC : \
  (!strncmp("digest",node,6)) ? CURLAUTH_DIGEST : \
  (!strncmp("gssnegotiate",node,12)) ? CURLAUTH_GSSNEGOTIATE : \
  (!strncmp("ntlm",node,4)) ? CURLAUTH_NTLM : \
  (!strncmp("anysafe",node,7)) ? CURLAUTH_ANYSAFE : \
  (!strncmp("any",node,3)) ? CURLAUTH_ANY : 0
#endif
/*
 * Convert the arguments to http_auth_types= / proxy_auth_types= into a
 * CURLAUTH bitmask. Accepts nil, an Integer mask, or one or more auth type
 * names (symbols/strings), either as separate args or as a single Array.
 */
static long ruby_curl_easy_auth_types_to_mask(VALUE args_ary) {
  long i, len;
  char* node = NULL;
  long mask = 0;
  VALUE first;

  /* easy.http_auth_types = [:basic, :digest] arrives as a single Array arg */
  if (RARRAY_LEN(args_ary) == 1 && RB_TYPE_P(rb_ary_entry(args_ary,0), T_ARRAY)) {
    args_ary = rb_ary_entry(args_ary,0);
  }

  len = RARRAY_LEN(args_ary);
  first = rb_ary_entry(args_ary,0);

  if (len == 1 && (first == Qnil || TYPE(first) == T_FIXNUM || TYPE(first) == T_BIGNUM)) {
    return first == Qnil ? 0 : NUM2LONG(first);
  }

  // we could have multiple values, but they should be symbols
  // rb_obj_as_string always yields a String, even if to_s misbehaves;
  // RSTRING_PTR on a raw rb_funcall result would crash if #to_s returned
  // a non-String (e.g. a Fixnum, whose VALUE isn't a real pointer).
  for( i = 0; i < len; ++i ) {
    VALUE node_str = rb_obj_as_string(rb_ary_entry(args_ary,i));
    node = StringValuePtr(node_str);
    mask |= CURL_HTTPAUTH_STR_TO_NUM(node);
  }
  return mask;
}

/*
 * call-seq:
 *   easy.http_auth_types = fixnum or nil             => fixnum or nil
 *   easy.http_auth_types = [:basic,:digest,:digest_ie,:gssnegotiate, :ntlm, :any, :anysafe]
 *
 * Set the HTTP authentication types that may be used for the following
 * +perform+ calls. This is a bitmap made by ORing together the
 * Curl::CURLAUTH constants.
 */
static VALUE ruby_curl_easy_http_auth_types_set(int argc, VALUE *argv, VALUE self) {
  ruby_curl_easy *rbce;
  VALUE args_ary;

  rb_scan_args(argc, argv, "*", &args_ary);
  rbce = ruby_curl_easy_get_handle(self);

  rbce->http_auth_types = ruby_curl_easy_auth_types_to_mask(args_ary);
  return LONG2NUM(rbce->http_auth_types);
}

/*
 * call-seq:
 *   easy.http_auth_types                             => fixnum or nil
 *
 * Obtain the HTTP authentication types that may be used for the following
 * +perform+ calls.
 */
static VALUE ruby_curl_easy_http_auth_types_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, http_auth_types, 0);
}

/*
 * call-seq:
 *   easy.proxy_auth_types = fixnum or nil            => fixnum or nil
 *   easy.proxy_auth_types = [:basic,:digest,:digest_ie,:gssnegotiate, :ntlm, :any, :anysafe]
 *
 * Set the proxy authentication types that may be used for the following
 * +perform+ calls. This is a bitmap made by ORing together the
 * Curl::CURLAUTH constants.
 */
static VALUE ruby_curl_easy_proxy_auth_types_set(int argc, VALUE *argv, VALUE self) {
  ruby_curl_easy *rbce;
  VALUE args_ary;

  rb_scan_args(argc, argv, "*", &args_ary);
  rbce = ruby_curl_easy_get_handle(self);

  rbce->proxy_auth_types = ruby_curl_easy_auth_types_to_mask(args_ary);
  return LONG2NUM(rbce->proxy_auth_types);
}

/*
 * call-seq:
 *   easy.proxy_auth_types                            => fixnum or nil
 *
 * Obtain the proxy authentication types that may be used for the following
 * +perform+ calls.
 */
static VALUE ruby_curl_easy_proxy_auth_types_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, proxy_auth_types, 0);
}

/*
 * call-seq:
 *   easy.max_redirects = fixnum or nil               => fixnum or nil
 *
 * Set the maximum number of redirections to follow in the following +perform+
 * calls. Set to -1 to allow an infinite number. When nil (the default), at
 * most 30 redirects are followed, matching libcurl 8.3+ on every libcurl
 * version. Setting this option only makes sense if +follow_location+ is also
 * set true.
 *
 * With libcurl >= 7.15.1, setting this to 0 will cause libcurl to refuse any
 * redirect.
 */
static VALUE ruby_curl_easy_max_redirects_set(VALUE self, VALUE max_redirs) {
  ruby_curl_easy *rbce;

  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  ruby_curl_easy_check_access(rbce);
  if (NIL_P(max_redirs)) {
    rbce->max_redirs = -1;
    rbce->max_redirs_set = 0;
  } else {
    rbce->max_redirs = NUM2LONG(max_redirs);
    rbce->max_redirs_set = 1;
  }
  rbce->safety_mutation_seq++;
  return max_redirs;
}

/*
 * call-seq:
 *   easy.max_redirects                               => fixnum or nil
 *
 * Obtain the maximum number of redirections to follow in the following
 * +perform+ calls.
 */
static VALUE ruby_curl_easy_max_redirects_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, max_redirs, -1);
}

/*
 * call-seq:
 *   easy.timeout = float, fixnum or nil              => numeric
 *
 * Set the maximum time in seconds that you allow the libcurl transfer
 * operation to take. Normally, name lookups can take a considerable time
 * and limiting operations to less than a few minutes risk aborting
 * perfectly normal operations.
 *
 * Set to nil (or zero) to disable timeout (it will then only timeout
 * on the system's internal timeouts).
 *
 * Uses timeout_ms internally instead of timeout because it allows for
 * better precision and libcurl will use the last set value when both
 * timeout and timeout_ms are set.
 *
 */
static VALUE ruby_curl_easy_timeout_set(VALUE self, VALUE timeout_s) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

  if (Qnil == timeout_s || NUM2DBL(timeout_s) <= 0.0) {
    rbce->timeout_ms = 0;
  } else {
    rbce->timeout_ms = (unsigned long)(NUM2DBL(timeout_s) * 1000);
  }
  rbce->safety_mutation_seq++;

  return DBL2NUM(rbce->timeout_ms / 1000.0);
}

/*
 * call-seq:
 *   easy.timeout                                     => numeric
 *
 * Obtain the maximum time in seconds that you allow the libcurl transfer
 * operation to take.
 *
 * Uses timeout_ms internally instead of timeout.
 *
 */
static VALUE ruby_curl_easy_timeout_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);
  return DBL2NUM(rbce->timeout_ms / 1000.0);
}

/*
 * call-seq:
 *   easy.timeout_ms = fixnum or nil                  => fixnum or nil
 *
 * Set the maximum time in milliseconds that you allow the libcurl transfer
 * operation to take. Normally, name lookups can take a considerable time
 * and limiting operations to less than a few minutes risk aborting
 * perfectly normal operations.
 *
 * Set to nil (or zero) to disable timeout (it will then only timeout
 * on the system's internal timeouts).
 */
static VALUE ruby_curl_easy_timeout_ms_set(VALUE self, VALUE timeout_ms) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

  if (Qnil == timeout_ms || NUM2DBL(timeout_ms) <= 0.0) {
    rbce->timeout_ms = 0;
  } else {
    rbce->timeout_ms = NUM2ULONG(timeout_ms);
  }
  rbce->safety_mutation_seq++;

  return ULONG2NUM(rbce->timeout_ms);
}

/*
 * call-seq:
 *   easy.timeout_ms                                  => fixnum or nil
 *
 * Obtain the maximum time in milliseconds that you allow the libcurl transfer
 * operation to take.
 */
static VALUE ruby_curl_easy_timeout_ms_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);
  return LONG2NUM(rbce->timeout_ms);
}

/*
 * call-seq:
 *   easy.connect_timeout = fixnum or nil             => fixnum or nil
 *
 * Set the maximum time in seconds that you allow the connection to the
 * server to take. This only limits the connection phase, once it has
 * connected, this option is of no more use.
 *
 * Set to nil (or zero) to disable connection timeout (it will then only
 * timeout on the system's internal timeouts).
 */
static VALUE ruby_curl_easy_connect_timeout_set(VALUE self, VALUE connect_timeout) {
  CURB_IMMED_SETTER(ruby_curl_easy, connect_timeout, 0);
}

/*
 * call-seq:
 *   easy.connect_timeout                             => fixnum or nil
 *
 * Obtain the maximum time in seconds that you allow the connection to the
 * server to take.
 */
static VALUE ruby_curl_easy_connect_timeout_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, connect_timeout, 0);
}

/*
 * call-seq:
 *   easy.connect_timeout_ms = fixnum or nil          => fixnum or nil
 *
 * Set the maximum time in milliseconds that you allow the connection to the
 * server to take. This only limits the connection phase, once it has
 * connected, this option is of no more use.
 *
 * Set to nil (or zero) to disable connection timeout (it will then only
 * timeout on the system's internal timeouts).
 */
static VALUE ruby_curl_easy_connect_timeout_ms_set(VALUE self, VALUE connect_timeout_ms) {
  CURB_IMMED_SETTER(ruby_curl_easy, connect_timeout_ms, 0);
}

/*
 * call-seq:
 *   easy.connect_timeout_ms                          => fixnum or nil
 *
 * Obtain the maximum time in milliseconds that you allow the connection to the
 * server to take.
 */
static VALUE ruby_curl_easy_connect_timeout_ms_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, connect_timeout_ms, 0);
}

/*
 * call-seq:
 *   easy.dns_cache_timeout = fixnum or nil           => fixnum or nil
 *
 * Set the dns cache timeout in seconds. Name resolves will be kept in
 * memory for this number of seconds. Set to zero (0) to completely disable
 * caching, or set to nil (or -1) to make the cached entries remain forever.
 * By default, libcurl caches this info for 60 seconds.
 */
static VALUE ruby_curl_easy_dns_cache_timeout_set(VALUE self, VALUE dns_cache_timeout) {
  CURB_IMMED_SETTER(ruby_curl_easy, dns_cache_timeout, -1);
}

/*
 * call-seq:
 *   easy.dns_cache_timeout                           => fixnum or nil
 *
 * Obtain the dns cache timeout in seconds.
 */
static VALUE ruby_curl_easy_dns_cache_timeout_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, dns_cache_timeout, -1);
}

/*
 * call-seq:
 *   easy.ftp_response_timeout = fixnum or nil        => fixnum or nil
 *
 * Set a timeout period (in seconds) on the amount of time that the server
 * is allowed to take in order to generate a response message for a command
 * before the session is considered hung. While curl is waiting for a
 * response, this value overrides +timeout+. It is recommended that if used
 * in conjunction with +timeout+, you set +ftp_response_timeout+ to a value
 * smaller than +timeout+.
 *
 * Ignored if libcurl version is < 7.10.8.
 */
static VALUE ruby_curl_easy_ftp_response_timeout_set(VALUE self, VALUE ftp_response_timeout) {
  CURB_IMMED_SETTER(ruby_curl_easy, ftp_response_timeout, 0);
}

/*
 * call-seq:
 *   easy.ftp_response_timeout                        => fixnum or nil
 *
 * Obtain the maximum time that libcurl will wait for FTP command responses.
 */
static VALUE ruby_curl_easy_ftp_response_timeout_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, ftp_response_timeout, 0);
}

/*
 * call-seq:
 *   easy.low_speed_limit = fixnum or nil        => fixnum or nil
 *
 * Set the transfer speed (in bytes per second) that the transfer should be
 * below during +low_speed_time+ seconds for the library to consider it too
 * slow and abort.
 */
static VALUE ruby_curl_easy_low_speed_limit_set(VALUE self, VALUE low_speed_limit) {
  CURB_IMMED_SETTER(ruby_curl_easy, low_speed_limit, 0);
}

/*
 * call-seq:
 *   easy.low_speed_limit                        => fixnum or nil
 *
 * Obtain the minimum transfer speed over +low_speed+time+ below which the
 * transfer will be aborted.
 */
static VALUE ruby_curl_easy_low_speed_limit_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, low_speed_limit, 0);
}

/*
 * call-seq:
 *   easy.low_speed_time = fixnum or nil        => fixnum or nil
 *
 * Set the time (in seconds) that the transfer should be below the
 * +low_speed_limit+ for the library to consider it too slow and abort.
 */
static VALUE ruby_curl_easy_low_speed_time_set(VALUE self, VALUE low_speed_time) {
  CURB_IMMED_SETTER(ruby_curl_easy, low_speed_time, 0);
}

/*
 * call-seq:
 *   easy.low_speed_time                        => fixnum or nil
 *
 * Obtain the time that the transfer should be below +low_speed_limit+ for
 * the library to abort it.
 */
static VALUE ruby_curl_easy_low_speed_time_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, low_speed_time, 0);
}

/*
 * call-seq:
 *   easy.max_send_speed_large = fixnum or nil        => fixnum or nil
 *
 * Set the maximal sending transfer speed (in bytes per second) 
 */
static VALUE ruby_curl_easy_max_send_speed_large_set(VALUE self, VALUE max_send_speed_large) {
  CURB_IMMED_SETTER(ruby_curl_easy, max_send_speed_large, 0);
}

/*
 * call-seq:
 *   easy.max_send_speed_large = fixnum or nil        => fixnum or nil
 *
 * Get the maximal sending transfer speed (in bytes per second) 
 */
static VALUE ruby_curl_easy_max_send_speed_large_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, max_send_speed_large, 0);
}

/*
 * call-seq:
 *   easy.max_recv_speed_large = fixnum or nil        => fixnum or nil
 *
 * Set the maximal receiving transfer speed (in bytes per second) 
 */
static VALUE ruby_curl_easy_max_recv_speed_large_set(VALUE self, VALUE max_recv_speed_large) {
  CURB_IMMED_SETTER(ruby_curl_easy, max_recv_speed_large, 0);
}

/*
 * call-seq:
 *   easy.max_recv_speed_large = fixnum or nil        => fixnum or nil
 *
 * Get the maximal receiving transfer speed (in bytes per second) 
 */
static VALUE ruby_curl_easy_max_recv_speed_large_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, max_recv_speed_large, 0);
}

/*
 * call-seq:
 *   easy.username = string                           => string
 *
 * Set the HTTP Authentication username.
 */
static VALUE ruby_curl_easy_username_set(VALUE self, VALUE username) {
#ifdef HAVE_CURLOPT_USERNAME
  CURB_OBJECT_HSETTER(ruby_curl_easy, username);
#else
  return Qnil;
#endif
}

/*
 * call-seq:
 *   easy.username                                    => string
 *
 * Get the current username
 */
static VALUE ruby_curl_easy_username_get(VALUE self) {
#ifdef HAVE_CURLOPT_USERNAME
  CURB_OBJECT_HGETTER(ruby_curl_easy, username);
#else
  return Qnil;
#endif
}

/*
 * call-seq:
 *   easy.password = string                           => string
 *
 * Set the HTTP Authentication password.
 */
static VALUE ruby_curl_easy_password_set(VALUE self, VALUE password) {
#ifdef HAVE_CURLOPT_PASSWORD
  CURB_OBJECT_HSETTER(ruby_curl_easy, password);
#else
  return Qnil;
#endif
}

/*
 * call-seq:
 *   easy.password                                    => string
 *
 * Get the current password
 */
static VALUE ruby_curl_easy_password_get(VALUE self) {
#ifdef HAVE_CURLOPT_PASSWORD
  CURB_OBJECT_HGETTER(ruby_curl_easy, password);
#else
  return Qnil;
#endif
}

/*
 * call-seq:
 *   easy.ssl_version = value                         => fixnum or nil
 *
 * Sets the version of SSL/TLS that libcurl will attempt to use. Valid
 * options are:
 *
 *   Curl::CURL_SSLVERSION_DEFAULT
 *   Curl::CURL_SSLVERSION_TLSv1 (TLS 1.x)
 *   Curl::CURL_SSLVERSION_SSLv2
 *   Curl::CURL_SSLVERSION_SSLv3
 *   Curl::CURL_SSLVERSION_TLSv1_0
 *   Curl::CURL_SSLVERSION_TLSv1_1
 *   Curl::CURL_SSLVERSION_TLSv1_2
 *   Curl::CURL_SSLVERSION_TLSv1_3
 */
static VALUE ruby_curl_easy_ssl_version_set(VALUE self, VALUE ssl_version) {
  CURB_IMMED_SETTER(ruby_curl_easy, ssl_version, -1);
}

/*
 * call-seq:
 *   easy.ssl_version                                 => fixnum
 *
 * Get the version of SSL/TLS that libcurl will attempt to use.
 */
static VALUE ruby_curl_easy_ssl_version_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, ssl_version, -1);
}

/*
 * call-seq:
 *   easy.use_ssl = value                             => fixnum or nil
 *
 * Ensure libcurl uses SSL for FTP connections. Valid options are Curl::CURL_USESSL_NONE,
 * Curl::CURL_USESSL_TRY, Curl::CURL_USESSL_CONTROL, and Curl::CURL_USESSL_ALL.
 */
static VALUE ruby_curl_easy_use_ssl_set(VALUE self, VALUE use_ssl) {
  CURB_IMMED_SETTER(ruby_curl_easy, use_ssl, -1);
}

/*
 * call-seq:
 *   easy.use_ssl                                     => fixnum
 *
 * Get the desired level for using SSL on FTP connections.
 */
static VALUE ruby_curl_easy_use_ssl_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, use_ssl, -1);
}

/*
 * call-seq:
 *   easy.ftp_filemethod = value                      => fixnum or nil
 *
 * Controls how libcurl reaches files on the server. Valid options are Curl::CURL_MULTICWD,
 * Curl::CURL_NOCWD, and Curl::CURL_SINGLECWD (see libcurl docs for CURLOPT_FTP_METHOD).
 */
static VALUE ruby_curl_easy_ftp_filemethod_set(VALUE self, VALUE ftp_filemethod) {
  CURB_IMMED_SETTER(ruby_curl_easy, ftp_filemethod, -1);
}

/*
 * call-seq:
 *   easy.ftp_filemethod                              => fixnum
 *
 * Get the configuration for how libcurl will reach files on the server.
 */
static VALUE ruby_curl_easy_ftp_filemethod_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, ftp_filemethod, -1);
}

/* ================== BOOL ATTRS ===================*/

/*
 * call-seq:
 *   easy.proxy_tunnel = boolean                      => boolean
 *
 * Configure whether this Curl instance will use proxy tunneling.
 */
static VALUE ruby_curl_easy_proxy_tunnel_set(VALUE self, VALUE proxy_tunnel) {
  ruby_curl_easy *ptr;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  ptr->proxy_tunnel = (proxy_tunnel == Qnil || proxy_tunnel == Qfalse) ? 0 : 1;
  ptr->safety_mutation_seq++;
  return proxy_tunnel;
}

/*
 * call-seq:
 *   easy.proxy_tunnel?                               => boolean
 *
 * Determine whether this Curl instance will use proxy tunneling.
 */
static VALUE ruby_curl_easy_proxy_tunnel_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, proxy_tunnel);
}

/*
 * call-seq:
 *   easy.fetch_file_time = boolean                   => boolean
 *
 * Configure whether this Curl instance will fetch remote file
 * times, if available.
 */
static VALUE ruby_curl_easy_fetch_file_time_set(VALUE self, VALUE fetch_file_time) {
  CURB_BOOLEAN_SETTER(ruby_curl_easy, fetch_file_time);
}

/*
 * call-seq:
 *   easy.fetch_file_time?                            => boolean
 *
 * Determine whether this Curl instance will fetch remote file
 * times, if available.
 */
static VALUE ruby_curl_easy_fetch_file_time_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, fetch_file_time);
}

/*
 * call-seq:
 *   easy.ssl_verify_peer = boolean                   => boolean
 *
 * Configure whether this Curl instance will verify the SSL peer
 * certificate. When true (the default), and the verification fails to
 * prove that the certificate is authentic, the connection fails. When
 * false, the connection succeeds regardless.
 *
 * Authenticating the certificate is not by itself very useful. You
 * typically want to ensure that the server, as authentically identified
 * by its certificate, is the server you mean to be talking to.
 * The ssl_verify_host? options controls that.
 */
static VALUE ruby_curl_easy_ssl_verify_peer_set(VALUE self, VALUE ssl_verify_peer) {
  CURB_BOOLEAN_SETTER(ruby_curl_easy, ssl_verify_peer);
}

/*
 * call-seq:
 *   easy.ssl_verify_peer?                            => boolean
 *
 * Determine whether this Curl instance will verify the SSL peer
 * certificate.
 */
static VALUE ruby_curl_easy_ssl_verify_peer_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, ssl_verify_peer);
}

/*
 * call-seq:
 *   easy.ssl_verify_host = [0, 1, 2]                   => [0, 1, 2]
 *
 * Configure whether this Curl instance will verify that the server cert
 * is for the server it is known as. When true (the default) the server
 * certificate must indicate that the server is the server to which you
 * meant to connect, or the connection fails. When false, the connection
 * will succeed regardless of the names in the certificate.
 *
 * this option controls is of the identity that the server claims.
 * The server could be lying. To control lying, see ssl_verify_peer? .
 */
static VALUE ruby_curl_easy_ssl_verify_host_set(VALUE self, VALUE ssl_verify_host) {
  ruby_curl_easy *ptr;

  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, ptr);
  CURB_CHECK_ACCESS_ruby_curl_easy(ptr);
  if (NIL_P(ssl_verify_host)) {
    ptr->ssl_verify_host = 0;
  } else {
    long value = NUM2LONG(ssl_verify_host);
    if (value != 0 && value != 1 && value != 2) {
      rb_raise(rb_eArgError, "Invalid ssl_verify_host %ld (expected 0 or 2)", value);
    }
    /* libcurl >= 7.28.1 rejects 1 with CURLE_BAD_FUNCTION_ARGUMENT; promote to 2
     * so callers enabling verification never silently retain a disabled setting. */
    ptr->ssl_verify_host = (value == 1) ? 2 : value;
  }

  return ssl_verify_host;
}

/*
 * call-seq:
 *   easy.ssl_verify_host                            => number
 *
 * Determine whether this Curl instance will verify that the server cert
 * is for the server it is known as.
 */
static VALUE ruby_curl_easy_ssl_verify_host_get(VALUE self) {
  CURB_IMMED_GETTER(ruby_curl_easy, ssl_verify_host, 0);
}

/*
 * call-seq:
 *   easy.header_in_body = boolean                    => boolean
 *
 * Configure whether this Curl instance will return HTTP headers
 * combined with body data. If this option is set true, both header
 * and body data will go to +body_str+ (or the configured +on_body+ handler).
 */
static VALUE ruby_curl_easy_header_in_body_set(VALUE self, VALUE header_in_body) {
  CURB_BOOLEAN_SETTER(ruby_curl_easy, header_in_body);
}

/*
 * call-seq:
 *   easy.header_in_body?                             => boolean
 *
 * Determine whether this Curl instance will return HTTP headers
 * combined with body data.
 */
static VALUE ruby_curl_easy_header_in_body_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, header_in_body);
}

/*
 * call-seq:
 *   easy.use_netrc = boolean                         => boolean
 *
 * Configure whether this Curl instance will use data from the user's
 * .netrc file for FTP connections.
 */
static VALUE ruby_curl_easy_use_netrc_set(VALUE self, VALUE use_netrc) {
  CURB_BOOLEAN_SETTER(ruby_curl_easy, use_netrc);
}

/*
 * call-seq:
 *   easy.use_netrc?                                  => boolean
 *
 * Determine whether this Curl instance will use data from the user's
 * .netrc file for FTP connections.
 */
static VALUE ruby_curl_easy_use_netrc_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, use_netrc);
}

/*
 * call-seq:
 *
 * easy = Curl::Easy.new
 * easy.autoreferer=true
 */
static VALUE ruby_curl_easy_autoreferer_set(VALUE self, VALUE autoreferer) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_idle_handle(self);

  if (Qtrue == autoreferer) {
    curl_easy_setopt(rbce->curl, CURLOPT_AUTOREFERER, 1);
  }
  else {
    curl_easy_setopt(rbce->curl, CURLOPT_AUTOREFERER, 0);
  }

  return autoreferer;
}

/*
 * call-seq:
 *   easy.follow_location?                            => boolean
 *
 * Determine whether this Curl instance will follow Location: headers
 * in HTTP responses.
 */
static VALUE ruby_curl_easy_follow_location_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, follow_location);
}

/*
 * call-seq:
 *   easy.unrestricted_auth = boolean                 => boolean
 *
 * Configure whether this Curl instance may use any HTTP authentication
 * method available when necessary.
 */
static VALUE ruby_curl_easy_unrestricted_auth_set(VALUE self, VALUE unrestricted_auth) {
  CURB_BOOLEAN_SETTER(ruby_curl_easy, unrestricted_auth);
}

/*
 * call-seq:
 *   easy.unrestricted_auth?                          => boolean
 *
 * Determine whether this Curl instance may use any HTTP authentication
 * method available when necessary.
 */
static VALUE ruby_curl_easy_unrestricted_auth_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, unrestricted_auth);
}

/*
 * call-seq:
 *   easy.verbose = boolean                           => boolean
 *
 * Configure whether this Curl instance gives verbose output to STDERR
 * during transfers. Ignored if this instance has an on_debug handler.
 */
static VALUE ruby_curl_easy_verbose_set(VALUE self, VALUE verbose) {
  CURB_BOOLEAN_SETTER(ruby_curl_easy, verbose);
}

/*
 * call-seq:
 *   easy.verbose?                                    => boolean
 *
 * Determine whether this Curl instance gives verbose output to STDERR
 * during transfers.
 */
static VALUE ruby_curl_easy_verbose_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, verbose);
}

/*
 * call-seq:
 *   easy.multipart_form_post = boolean               => boolean
 *
 * Configure whether this Curl instance uses multipart/formdata content
 * type for HTTP POST requests. If this is false (the default), then the
 * application/x-www-form-urlencoded content type is used for the form
 * data.
 *
 * If this is set true, you must pass one or more PostField instances
 * to the http_post method - no support for posting multipart forms from
 * a string is provided.
 */
static VALUE ruby_curl_easy_multipart_form_post_set(VALUE self, VALUE multipart_form_post)
{
  CURB_BOOLEAN_SETTER(ruby_curl_easy, multipart_form_post);
}

/*
 * call-seq:
 *   easy.multipart_form_post?                        => boolean
 *
 * Determine whether this Curl instance uses multipart/formdata content
 * type for HTTP POST requests.
 */
static VALUE ruby_curl_easy_multipart_form_post_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, multipart_form_post);
}

/*
 * call-seq:
 *   easy.enable_cookies = boolean                    => boolean
 *
 * Configure whether the libcurl cookie engine is enabled for this Curl::Easy
 * instance. When enabled, cookies received via Set-Cookie are stored by libcurl
 * and automatically sent on subsequent matching requests. Use +easy.cookiefile+
 * to load cookies and +easy.cookiejar+ to persist them.
 *
 * This setting is independent from the manual Cookie header set via +easy.cookies+.
 * The manual header is additive and can be cleared by assigning an empty string.
 */
static VALUE ruby_curl_easy_enable_cookies_set(VALUE self, VALUE enable_cookies)
{
  CURB_BOOLEAN_SETTER(ruby_curl_easy, enable_cookies);
}

/*
 * call-seq:
 *   easy.enable_cookies?                             => boolean
 *
 * Determine whether the libcurl cookie engine is enabled for this
 * Curl::Easy instance.
 */
static VALUE ruby_curl_easy_enable_cookies_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, enable_cookies);
}

/*
 * call-seq:
 *   easy.ignore_content_length = boolean
 *
 * Configure whether this Curl::Easy instance should ignore the content
 * length header.
 */
static VALUE ruby_curl_easy_ignore_content_length_set(VALUE self, VALUE ignore_content_length)
{
  CURB_BOOLEAN_SETTER(ruby_curl_easy, ignore_content_length);
}

/*
 * call-seq:
 *   easy.ignore_content_length?                             => boolean
 *
 * Determine whether this Curl::Easy instance ignores the content
 * length header.
 */
static VALUE ruby_curl_easy_ignore_content_length_q(VALUE self) {
  CURB_BOOLEAN_GETTER(ruby_curl_easy, ignore_content_length);
}

/*
 * call-seq:
 *   easy.resolve_mode                                      => symbol
 *
 * Determines what type of IP address this Curl::Easy instance
 * resolves DNS names to.
 */
static VALUE ruby_curl_easy_resolve_mode(VALUE self) {
  ruby_curl_easy *rbce;
  unsigned short rm;
  rbce = ruby_curl_easy_get_handle(self);

  rm = rbce->resolve_mode;

  switch(rm) {
    case CURL_IPRESOLVE_V4:
      return rb_easy_sym("ipv4");
    case CURL_IPRESOLVE_V6:
      return rb_easy_sym("ipv6");
    default:
      return rb_easy_sym("auto");
  }
}

/*
 * call-seq:
 *   easy.resolve_mode = symbol                             => symbol
 *
 * Configures what type of IP address this Curl::Easy instance
 * resolves DNS names to. Valid options are:
 *
 * [:auto]  resolves DNS names to all IP versions your system allows
 * [:ipv4]  resolves DNS names to IPv4 only
 * [:ipv6]  resolves DNS names to IPv6 only
 */
static VALUE ruby_curl_easy_resolve_mode_set(VALUE self, VALUE resolve_mode) {
  if (TYPE(resolve_mode) != T_SYMBOL) {
    rb_raise(rb_eTypeError, "Must pass a symbol");
    return Qnil;
  } else {
    ruby_curl_easy *rbce;
    ID resolve_mode_id;
    rbce = ruby_curl_easy_get_handle(self);

    resolve_mode_id = rb_to_id(resolve_mode);

    if (resolve_mode_id == rb_intern("auto")) {
      rbce->resolve_mode = CURL_IPRESOLVE_WHATEVER;
      return resolve_mode;
    } else if (resolve_mode_id == rb_intern("ipv4")) {
      rbce->resolve_mode = CURL_IPRESOLVE_V4;
      return resolve_mode;
    } else if (resolve_mode_id == rb_intern("ipv6")) {
      rbce->resolve_mode = CURL_IPRESOLVE_V6;
      return resolve_mode;
    } else {
      rb_raise(rb_eArgError, "Must set to one of :auto, :ipv4, :ipv6");
      return Qnil;
    }
  }
}

/*
 * call-seq:
 *   easy.network_policy                                      => symbol
 *
 * Determine which native network policy will be enforced when libcurl opens
 * sockets for this handle.
 */
static VALUE ruby_curl_easy_network_policy_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

  switch (rbce->network_policy) {
  case CURB_NETWORK_POLICY_PUBLIC:
    return ID2SYM(idNetworkPolicyPublic);
  case CURB_NETWORK_POLICY_NONE:
  default:
    return ID2SYM(idNetworkPolicyNone);
  }
}

/*
 * call-seq:
 *   easy.network_policy = symbol                             => symbol
 *
 * Supported values:
 * [:none]    disables native destination checks.
 * [:public]  blocks loopback, private, link-local, multicast,
 *            unspecified, metadata, and other non-public addresses.
 */
static VALUE ruby_curl_easy_network_policy_set(VALUE self, VALUE network_policy) {
  ruby_curl_easy *rbce;
  ID network_policy_id;

  rbce = ruby_curl_easy_get_handle(self);

  if (NIL_P(network_policy)) {
    if (rbce->network_policy != CURB_NETWORK_POLICY_NONE) {
      rbce->network_policy = CURB_NETWORK_POLICY_NONE;
      curb_clear_network_allowed_cidr_rules(rbce);
      rbce->safety_mutation_seq++;
      rbce->safety_policy_version++;
    }
    return ID2SYM(idNetworkPolicyNone);
  }

  if (TYPE(network_policy) != T_SYMBOL) {
    rb_raise(rb_eTypeError, "network_policy must be a Symbol");
  }

  network_policy_id = rb_to_id(network_policy);

  if (network_policy_id == idNetworkPolicyNone) {
    if (rbce->network_policy != CURB_NETWORK_POLICY_NONE || rbce->allow_proxy != 0) {
      rbce->network_policy = CURB_NETWORK_POLICY_NONE;
      rbce->allow_proxy = 0;
      curb_clear_network_allowed_cidr_rules(rbce);
      rbce->safety_mutation_seq++;
      rbce->safety_policy_version++;
    }
    return network_policy;
  } else if (network_policy_id == idNetworkPolicyPublic) {
#ifndef CURB_HAVE_OPENSOCKET_NETWORK_POLICY
    rb_raise(rb_eNotImpError, "network_policy=:public requires CURLOPT_OPENSOCKETFUNCTION support");
#else
    if (rbce->network_policy != CURB_NETWORK_POLICY_PUBLIC || rbce->allow_proxy != 0) {
      rbce->network_policy = CURB_NETWORK_POLICY_PUBLIC;
      rbce->allow_proxy = 0;
      rbce->safety_mutation_seq++;
      rbce->safety_policy_version++;
    }
    return network_policy;
#endif
  }

  rb_raise(rb_eArgError, "network_policy must be one of :none, :public");
}

/*
 * call-seq:
 *   easy.unsafe_destination_error                             => string or nil
 *
 * Return the native network policy block reason from the most recent transfer.
 */
static VALUE ruby_curl_easy_unsafe_destination_error_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

  if (rbce->unsafe_destination_blocked && rbce->unsafe_destination_error[0]) {
    return rb_str_new2(rbce->unsafe_destination_error);
  }

  return Qnil;
}

#ifdef HAVE_CURLOPT_UNIX_SOCKET_PATH
/*
 * call-seq:
 *   easy.unix_socket_path                             => string or nil
 *
 * Return the configured Unix socket path, if set through CURLOPT_UNIX_SOCKET_PATH.
 */
static VALUE ruby_curl_easy_unix_socket_path_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

  return rb_easy_get("unix_socket_path");
}
#endif

/*
 * call-seq:
 *   easy.http_version = Curl::HTTP_1_1               => Curl::HTTP_1_1
 *
 * Force libcurl to use a specific HTTP protocol version. By default libcurl
 * negotiates the highest version supported by both peers. Supported constants
 * include Curl::HTTP_NONE, Curl::HTTP_1_0, Curl::HTTP_1_1, Curl::HTTP_2_0,
 * Curl::HTTP_2TLS, and Curl::HTTP_2_PRIOR_KNOWLEDGE (when provided by libcurl).
 */
static VALUE ruby_curl_easy_http_version_set(VALUE self, VALUE version) {
  ruby_curl_easy *rbce;
  long http_version;

  rbce = ruby_curl_easy_get_handle(self);

  if (NIL_P(version)) {
    http_version = CURL_HTTP_VERSION_NONE;
  } else {
    http_version = NUM2LONG(version);
  }

  rbce->http_version = http_version;

  return version;
}

/*
 * call-seq:
 *   easy.http_version                                => integer
 *
 * Returns the HTTP protocol version currently configured.
 */
static VALUE ruby_curl_easy_http_version_get(VALUE self) {
  ruby_curl_easy *rbce;

  rbce = ruby_curl_easy_get_handle(self);

  return LONG2NUM(rbce->http_version);
}


/* ================= EVENT PROCS ================== */

/*
 * call-seq:
 *   easy.on_body { |body_data| ... }                 => <old handler>
 *
 * Assign or remove the +on_body+ handler for this Curl::Easy instance.
 * To remove a previously-supplied handler, call this method with no
 * attached block.
 *
 * The +on_body+ handler is called for each chunk of response body passed back
 * by libcurl during +perform+. It should perform any processing necessary,
 * and return the actual number of bytes handled. Normally, this will
 * equal the length of the data string, and CURL will continue processing.
 * If the returned length does not equal the input length, CURL will abort
 * the processing with a Curl::Err::AbortedByCallbackError.
 */
static VALUE ruby_curl_easy_on_body_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, body_proc);
}

/*
 * call-seq:
 *   easy.on_success { |easy| ... }                   => <old handler>
 *
 * Assign or remove the +on_success+ handler for this Curl::Easy instance.
 * To remove a previously-supplied handler, call this method with no
 * attached block.
 *
 * The +on_success+ handler is called when the request is finished with a
 * status of 20x
 */
static VALUE ruby_curl_easy_on_success_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, success_proc);
}

/*
 * call-seq:
 *   easy.on_failure {|easy,code| ... }               => <old handler>
 *
 * Assign or remove the +on_failure+ handler for this Curl::Easy instance.
 * To remove a previously-supplied handler, call this method with no
 * attached block.
 *
 * The +on_failure+ handler is called when the request is finished with a
 * status of 50x
 */
static VALUE ruby_curl_easy_on_failure_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, failure_proc);
}

/*
 * call-seq:
 *  easy.on_missing {|easy,code| ... }                => <old handler;>
 *
 *  Assign or remove the on_missing handler for this Curl::Easy instance.
 *  To remove a previously-supplied handler, call this method with no attached
 *  block.
 *
 *  The +on_missing+ handler is called when request is finished with a
 *  status of 40x
 */
static VALUE ruby_curl_easy_on_missing_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, missing_proc);
}

/*
 * call-seq:
 *  easy.on_redirect {|easy,code| ... }                => <old handler;>
 *
 *  Assign or remove the on_redirect handler for this Curl::Easy instance.
 *  To remove a previously-supplied handler, call this method with no attached
 *  block.
 *
 *  The +on_redirect+ handler is called when request is finished with a
 *  status of 30x
 */
static VALUE ruby_curl_easy_on_redirect_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, redirect_proc);
}

/*
 * call-seq:
 *   easy.on_complete {|easy| ... }                   => <old handler>
 *
 * Assign or remove the +on_complete+ handler for this Curl::Easy instance.
 * To remove a previously-supplied handler, call this method with no
 * attached block.
 *
 * The +on_complete+ handler is called when the request is finished.
 */
static VALUE ruby_curl_easy_on_complete_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, complete_proc);
}

/*
 * call-seq:
 *   easy.on_header { |header_data| ... }             => <old handler>
 *
 * Assign or remove the +on_header+ handler for this Curl::Easy instance.
 * To remove a previously-supplied handler, call this method with no
 * attached block.
 *
 * The +on_header+ handler is called for each chunk of response header passed
 * back by libcurl during +perform+. The semantics are the same as for the
 * block supplied to +on_body+.
 */
static VALUE ruby_curl_easy_on_header_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, header_proc);
}

/*
 * call-seq:
 *   easy.on_progress { |dl_total, dl_now, ul_total, ul_now| ... } => <old handler>
 *
 * Assign or remove the +on_progress+ handler for this Curl::Easy instance.
 * To remove a previously-supplied handler, call this method with no
 * attached block.
 *
 * The +on_progress+ handler is called regularly by libcurl (approximately once
 * per second) during transfers to allow the application to receive progress
 * information. There is no guarantee that the reported progress will change
 * between calls.
 *
 * The result of the block call determines whether libcurl continues the transfer.
 * Returning a non-true value (i.e. nil or false) will cause the transfer to abort,
 * throwing a Curl::Err::AbortedByCallbackError.
 */
static VALUE ruby_curl_easy_on_progress_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, progress_proc);
}

/*
 * call-seq:
 *   easy.on_debug { |type, data| ... }               => <old handler>
 *
 * Assign or remove the +on_debug+ handler for this Curl::Easy instance.
 * To remove a previously-supplied handler, call this method with no
 * attached block.
 *
 * The +on_debug+ handler, if configured, will receive detailed information
 * from libcurl during the perform call. This can be useful for debugging.
 * Setting a debug handler overrides libcurl's internal handler, disabling
 * any output from +verbose+, if set.
 *
 * The type argument will match one of the Curl::Easy::CURLINFO_XXXX
 * constants, and specifies the kind of information contained in the
 * data. The data is passed as a String.
 */
static VALUE ruby_curl_easy_on_debug_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_HSETTER(ruby_curl_easy, debug_proc);
}


/* =================== PERFORM =====================*/

/* CR or LF in a header line would let the value inject extra headers or
 * split the request; libcurl sends header strings verbatim. NUL would
 * silently truncate the line. */
static void curb_check_header_line_len(const char *ptr, long len, const char *what) {
  if (memchr(ptr, '\r', (size_t)len) || memchr(ptr, '\n', (size_t)len) || memchr(ptr, '\0', (size_t)len)) {
    rb_raise(rb_eArgError, "%s must not contain CR, LF, or NUL characters", what);
  }
}

static void curb_check_header_line(VALUE str, const char *what) {
  curb_check_header_line_len(RSTRING_PTR(str), RSTRING_LEN(str), what);
}

/* A String for the option stored under pre-interned sym_key. */
static VALUE curb_easy_opt_string_sym(ruby_curl_easy *rbce, VALUE sym_key) {
  VALUE value = rb_hash_aref(rbce->opts, sym_key);
  if (NIL_P(value)) return Qnil;
  return RB_TYPE_P(value, T_STRING) ? value : rb_str_to_str(value);
}

static const char *curb_opt_ptr(ruby_curl_easy *rbce, VALUE sym_key, VALUE *keepalive) {
  VALUE value = curb_easy_opt_string_sym(rbce, sym_key);
  *keepalive = value;
  return NIL_P(value) ? NULL : RSTRING_PTR(value);
}

static int curb_slist_has_header(const struct curl_slist *list, const char *name) {
  size_t name_len = strlen(name);
  for (; list; list = list->next) {
    const char *line = list->data;
    if (line && STRNCASECMP(line, name, name_len) == 0 &&
        (line[name_len] == ':' || line[name_len] == ';')) {
      return 1;
    }
  }
  return 0;
}

/* Format "name: value" (or "name:" when allow_empty_removal && val_len == 0)
 * directly into a stack buffer (falling back to heap only for oversized lines)
 * so building HTTP/proxy header slists allocates zero Ruby Strings. */
static void curb_append_header_pair(struct curl_slist **list,
                                    struct curl_slist **tail,
                                    VALUE name_obj,
                                    VALUE value_obj,
                                    int allow_empty_removal,
                                    const char *what,
                                    const char *oom_msg) {
  VALUE name = RB_TYPE_P(name_obj, T_STRING) ? name_obj : rb_obj_as_string(name_obj);
  VALUE value = RB_TYPE_P(value_obj, T_STRING) ? value_obj : rb_obj_as_string(value_obj);
  long nlen = RSTRING_LEN(name);
  long vlen = RSTRING_LEN(value);
  int empty_removal = allow_empty_removal && vlen == 0;
  size_t sep_len = empty_removal ? 1 : 2;
  size_t needed;
  char stack_buf[512];
  char *buf = stack_buf;
  struct curl_slist *node;

  curb_check_header_line_len(RSTRING_PTR(name), nlen, what);
  curb_check_header_line_len(RSTRING_PTR(value), vlen, what);

  if ((size_t)nlen > SIZE_MAX - sep_len - 1 ||
      (size_t)vlen > SIZE_MAX - (size_t)nlen - sep_len - 1) {
    rb_raise(rb_eNoMemError, "%s", oom_msg);
  }
  needed = (size_t)nlen + sep_len + (size_t)vlen + 1;
  if (needed > sizeof(stack_buf)) {
    buf = ALLOC_N(char, needed);
  }
  /* Fetch RSTRING_PTR after ALLOC_N in case allocation triggered GC/compaction. */
  memcpy(buf, RSTRING_PTR(name), (size_t)nlen);
  buf[nlen] = ':';
  if (!empty_removal) {
    buf[nlen + 1] = ' ';
    memcpy(buf + nlen + 2, RSTRING_PTR(value), (size_t)vlen);
  }
  buf[needed - 1] = '\0';

  node = curb_slist_append_tail(list, tail, buf);
  if (buf != stack_buf) {
    xfree(buf);
  }
  RB_GC_GUARD(name);
  RB_GC_GUARD(value);

  if (!node) {
    rb_raise(rb_eNoMemError, "%s", oom_msg);
  }
}

static void curb_append_header_line_obj(struct curl_slist **list,
                                        struct curl_slist **tail,
                                        VALUE obj,
                                        int allow_empty_removal,
                                        const char *what,
                                        const char *oom_msg) {
  if (RB_TYPE_P(obj, T_ARRAY)) {
    curb_append_header_pair(list, tail, rb_ary_entry(obj, 0), rb_ary_entry(obj, 1),
                            allow_empty_removal, what, oom_msg);
  } else {
    VALUE line = RB_TYPE_P(obj, T_STRING) ? obj : rb_obj_as_string(obj);
    StringValue(line);
    curb_check_header_line(line, what);
    struct curl_slist *node = curb_slist_append_tail(list, tail, RSTRING_PTR(line));
    RB_GC_GUARD(line);
    if (!node) {
      rb_raise(rb_eNoMemError, "%s", oom_msg);
    }
  }
}

struct header_hash_foreach_args {
  struct curl_slist **list;
  struct curl_slist **tail;
  int allow_empty_removal;
  const char *what;
  const char *oom_msg;
};

static int curb_header_hash_foreach_cb(VALUE key, VALUE val, VALUE arg) {
  struct header_hash_foreach_args *a = (struct header_hash_foreach_args *)arg;
  curb_append_header_pair(a->list, a->tail, key, val, a->allow_empty_removal, a->what, a->oom_msg);
  return ST_CONTINUE;
}

static void curb_append_headers_collection(struct curl_slist **list,
                                           struct curl_slist **tail,
                                           VALUE headers,
                                           int allow_empty_removal,
                                           const char *what,
                                           const char *oom_msg) {
  if (RB_TYPE_P(headers, T_HASH)) {
    struct header_hash_foreach_args a = { list, tail, allow_empty_removal, what, oom_msg };
    rb_hash_foreach(headers, curb_header_hash_foreach_cb, (VALUE)&a);
  } else if (RB_TYPE_P(headers, T_ARRAY)) {
    long i;
    for (i = 0; i < RARRAY_LEN(headers); i++) {
      curb_append_header_line_obj(list, tail, rb_ary_entry(headers, i), allow_empty_removal, what, oom_msg);
    }
  } else {
    curb_append_header_line_obj(list, tail, headers, allow_empty_removal, what, oom_msg);
  }
}

static void curb_append_cookie_header(struct curl_slist **list,
                                      struct curl_slist **tail,
                                      VALUE cookies) {
  long clen = RSTRING_LEN(cookies);
  size_t needed;
  char stack_buf[512];
  char *buf = stack_buf;
  struct curl_slist *node;

  if ((size_t)clen > SIZE_MAX - 9) {
    rb_raise(rb_eNoMemError, "Failed to append to headers list");
  }
  needed = 8 + (size_t)clen + 1; /* "Cookie: " + cookies + '\0' */
  if (needed > sizeof(stack_buf)) {
    buf = ALLOC_N(char, needed);
  }
  memcpy(buf, "Cookie: ", 8);
  /* Fetch RSTRING_PTR after ALLOC_N in case allocation triggered GC/compaction. */
  memcpy(buf + 8, RSTRING_PTR(cookies), (size_t)clen);
  buf[8 + clen] = '\0';

  node = curb_slist_append_tail(list, tail, buf);
  if (buf != stack_buf) {
    xfree(buf);
  }
  RB_GC_GUARD(cookies);

  if (!node) {
    rb_raise(rb_eNoMemError, "Failed to append to headers list");
  }
}

static void curb_append_string_slist_array(struct curl_slist **list,
                                           VALUE ary,
                                           int check_crlf,
                                           const char *what,
                                           const char *oom_msg) {
  struct curl_slist *tail = *list;
  long i;
  if (tail) {
    while (tail->next) tail = tail->next;
  }
  for (i = 0; i < RARRAY_LEN(ary); i++) {
    VALUE item = rb_ary_entry(ary, i);
    VALUE str = RB_TYPE_P(item, T_STRING) ? item : rb_obj_as_string(item);
    StringValue(str);
    if (check_crlf) {
      curb_check_header_line(str, what);
    }
    struct curl_slist *node = curb_slist_append_tail(list, &tail, RSTRING_PTR(str));
    RB_GC_GUARD(str);
    if (!node) {
      rb_raise(rb_eNoMemError, "%s", oom_msg);
    }
  }
}

/***********************************************
 *
 * Setup a connection
 *
 * Always returns Qtrue, rb_raise on error.
 */
static VALUE ruby_curl_easy_setup_body(VALUE arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)arg;
  CURL *curl;
  VALUE url, _url = rb_hash_aref(rbce->opts, sym_url);
  VALUE opt_val = Qnil;
  struct curl_slist **hdrs = &(rbce->curl_headers);
  struct curl_slist **phdrs = &(rbce->curl_proxy_headers);
  struct curl_slist **cmds = &(rbce->curl_ftp_commands);
  struct curl_slist **rslv = &(rbce->curl_resolve);
  struct curl_slist **cnto = &(rbce->curl_connect_to);
  int public_policy_disables_proxy;

  curl = rbce->curl;
  public_policy_disables_proxy = rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC && !rbce->allow_proxy;
  rbce->callback_error = Qnil;
  rbce->unsafe_destination_blocked = 0;
  memset(rbce->unsafe_destination_error, 0, CURL_ERROR_SIZE);

  if (_url == Qnil) {
    rb_raise(eCurlErrError, "No URL supplied");
  }

  url = rb_check_string_type(_url);
  curl_easy_setopt(curl, CURLOPT_URL, StringValuePtr(url));

#ifdef HAVE_CURLOPT_DOH_URL
  {
    const char *doh_cstr = curb_opt_ptr(rbce, sym_doh_url, &opt_val);
    curl_easy_setopt(curl, CURLOPT_DOH_URL, doh_cstr);
    RB_GC_GUARD(opt_val);
  }
#endif

#ifdef HAVE_CURLOPT_DNS_SERVERS
  {
    const char *dns_cstr = curb_opt_ptr(rbce, sym_dns_servers, &opt_val);
    if (rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC && dns_cstr) {
      rb_raise(eCurlErrUnsafeDestination, "DNS server overrides are disabled by public network policy");
    }
    curl_easy_setopt(curl, CURLOPT_DNS_SERVERS, dns_cstr);
    RB_GC_GUARD(opt_val);
  }
#endif

  VALUE allowed_hosts = rb_hash_aref(rbce->opts, sym_allowed_hosts);
  if (!NIL_P(allowed_hosts) && RARRAY_LEN(allowed_hosts) == 0) {
    rb_raise(eCurlErrUnsafeDestination, "empty host allowlist blocks all destinations");
  }
#ifdef CURB_HAVE_PREREQ_HOST_POLICY
  if (!NIL_P(allowed_hosts)) {
    if (!rbce->network_allowed_hosts_set) {
      curb_prepare_network_allowed_hosts(rbce);
    }
    curl_easy_setopt(curl, CURLOPT_PREREQFUNCTION, curb_host_allowlist_prereq);
    curl_easy_setopt(curl, CURLOPT_PREREQDATA, rbce);
  } else {
    curb_clear_network_allowed_hosts(rbce);
    curl_easy_setopt(curl, CURLOPT_PREREQFUNCTION, NULL);
    curl_easy_setopt(curl, CURLOPT_PREREQDATA, NULL);
  }
#else
  curb_clear_network_allowed_hosts(rbce);
#endif

#ifdef CURB_HAVE_OPENSOCKET_NETWORK_POLICY
  if (rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC) {
    if (!rbce->network_allowed_cidr_rules_set && !NIL_P(rb_hash_aref(rbce->opts, sym_allowed_cidrs))) {
      curb_prepare_network_allowed_cidr_rules(rbce);
    }
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, curb_opensocket_callback);
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, rbce);
#ifdef HAVE_CURLOPT_FRESH_CONNECT
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);
#endif
#ifdef HAVE_CURLOPT_FORBID_REUSE
    curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, 1L);
#endif
#ifdef HAVE_CURLOPT_UNIX_SOCKET_PATH
    if (!rbce->allow_unix_socket) {
      curl_easy_setopt(curl, CURLOPT_UNIX_SOCKET_PATH, NULL);
    }
#endif
  } else {
    curb_clear_network_allowed_cidr_rules(rbce);
#ifndef _WIN32
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, curb_opensocket_callback);
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, rbce);
#else
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, NULL);
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, NULL);
#endif
#ifdef HAVE_CURLOPT_FRESH_CONNECT
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 0L);
#endif
#ifdef HAVE_CURLOPT_FORBID_REUSE
    curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, rbce->forbid_reuse_set ? rbce->forbid_reuse : 0L);
#endif
  }
  /* With a protocol allowlist, libcurl enforces it (UnsupportedProtocolError)
   * and an explicit :file entry is a deliberate opt-in. */
  if (rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC && !rbce->protocols_set) {
    curb_check_public_url_scheme(StringValueCStr(url));
  }
#ifdef HAVE_CURLOPT_DOH_URL
  /* After the CIDR rules above are prepared. */
  if (rbce->network_policy == CURB_NETWORK_POLICY_PUBLIC) {
    const char *doh_cstr = curb_opt_ptr(rbce, sym_doh_url, &opt_val);
    if (doh_cstr) {
      curb_check_public_doh_url(rbce, doh_cstr);
      RB_GC_GUARD(opt_val);
    }
  }
#endif
#endif

  // network stuff and auth
  {
    const char *iface = curb_opt_ptr(rbce, sym_interface_hm, &opt_val);
    curl_easy_setopt(curl, CURLOPT_INTERFACE, iface);
    RB_GC_GUARD(opt_val);
  }

#if defined(HAVE_CURLOPT_USERNAME) && defined(HAVE_CURLOPT_PASSWORD)
  {
    VALUE user_val = Qnil, pass_val = Qnil;
    const char *uname = curb_opt_ptr(rbce, sym_username, &user_val);
    curl_easy_setopt(curl, CURLOPT_USERNAME, uname);
    const char *upass = curb_opt_ptr(rbce, sym_password, &pass_val);
    curl_easy_setopt(curl, CURLOPT_PASSWORD, upass);
    const char *upwd = curb_opt_ptr(rbce, sym_userpwd, &opt_val);
    if (upwd) {
      curl_easy_setopt(curl, CURLOPT_USERPWD, upwd);
    } else if (NIL_P(user_val) && NIL_P(pass_val)) { /* USERPWD also clears the separate credentials */
      curl_easy_setopt(curl, CURLOPT_USERPWD, NULL);
    }
    RB_GC_GUARD(user_val);
    RB_GC_GUARD(pass_val);
    RB_GC_GUARD(opt_val);
  }
#else
  {
    const char *upwd = curb_opt_ptr(rbce, sym_userpwd, &opt_val);
    curl_easy_setopt(curl, CURLOPT_USERPWD, upwd);
    RB_GC_GUARD(opt_val);
  }
#endif

  if (public_policy_disables_proxy) {
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_PROXYUSERPWD, NULL);
  } else {
    const char *proxy = curb_opt_ptr(rbce, sym_proxy_url, &opt_val);
    curl_easy_setopt(curl, CURLOPT_PROXY, proxy);
    RB_GC_GUARD(opt_val);

    const char *ppwd = curb_opt_ptr(rbce, sym_proxypwd, &opt_val);
    curl_easy_setopt(curl, CURLOPT_PROXYUSERPWD, ppwd);
    RB_GC_GUARD(opt_val);
  }

#ifdef HAVE_CURLOPT_NOPROXY
  {
    const char *noproxy = curb_opt_ptr(rbce, sym_noproxy, &opt_val);
    curl_easy_setopt(curl, CURLOPT_NOPROXY, noproxy);
    RB_GC_GUARD(opt_val);
  }
#endif

  // body/header procs
  rbce->downloaded_body_bytes = 0;
  rbce->body_ruby_fallback = 0;
  rbce->header_ruby_fallback = 0;
  rbce->body_limit_exceeded = 0;
  rbce->buf_oom = 0;

  VALUE body_proc = rb_hash_aref(rbce->opts, sym_body_proc);
  VALUE header_proc = rb_hash_aref(rbce->opts, sym_header_proc);
  VALUE progress_proc = rb_hash_aref(rbce->opts, sym_progress_proc);
  VALUE debug_proc = rb_hash_aref(rbce->opts, sym_debug_proc);

  if (!NIL_P(body_proc)) {
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, (curl_write_callback)&proc_data_handler_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, rbce);
    /* clear out the body_data if it was set */
    curb_native_buf_free(&rbce->body_buf);
    rbce->body_buf_active = 0;
    rbce->body_materialized = 0;
    rb_hash_delete(rbce->opts, sym_body_data);
  } else {
    if (rbce->body_buf.cap > CURB_NATIVE_BUF_REUSE_BODY_MAX) {
      curb_native_buf_free(&rbce->body_buf);
    } else {
      rbce->body_buf.len = 0;
    }
    if (rbce->body_materialized) {
      rb_hash_delete(rbce->opts, sym_body_data);
      rbce->body_materialized = 0;
    }
    rbce->body_buf_active = 1;
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, (curl_write_callback)&default_body_handler);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, rbce);
  }

  if (!NIL_P(header_proc)) {
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, (curl_write_callback)&proc_data_handler_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, rbce);
    /* clear out the header_data if it was set */
    curb_native_buf_free(&rbce->header_buf);
    rbce->header_buf_active = 0;
    rbce->header_materialized = 0;
    rb_hash_delete(rbce->opts, sym_header_data);
  } else {
    if (rbce->header_buf.cap > CURB_NATIVE_BUF_REUSE_HEADER_MAX) {
      curb_native_buf_free(&rbce->header_buf);
    } else {
      rbce->header_buf.len = 0;
    }
    if (rbce->header_materialized) {
      rb_hash_delete(rbce->opts, sym_header_data);
      rbce->header_materialized = 0;
    }
    rbce->header_buf_active = 1;
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, (curl_write_callback)&default_header_handler);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, rbce);
  }
  curb_easy_sync_gc_memory(rbce);

  /* encoding */
  {
    VALUE encoding = curb_easy_opt_string_sym(rbce, sym_encoding);
    if (!NIL_P(encoding)) {
      curb_check_header_line(encoding, "Accept-Encoding header");
      curl_easy_setopt(curl, CURLOPT_ENCODING, StringValueCStr(encoding));
      RB_GC_GUARD(encoding);
    }
  }

  // progress and debug procs
  if (!NIL_P(progress_proc)) {
#ifdef HAVE_CURLOPT_XFERINFOFUNCTION
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &proc_xferinfo_handler);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, rbce);
#else
    curl_easy_setopt(curl, CURLOPT_PROGRESSFUNCTION, (curl_progress_callback)&proc_progress_handler);
    curl_easy_setopt(curl, CURLOPT_PROGRESSDATA, rbce);
#endif
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  } else {
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
#ifdef HAVE_CURLOPT_XFERINFOFUNCTION
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, rbce);
#else
    curl_easy_setopt(curl, CURLOPT_PROGRESSDATA, rbce);
#endif
  }

  if (!NIL_P(debug_proc)) {
    curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, (curl_debug_callback)&proc_debug_handler);
    curl_easy_setopt(curl, CURLOPT_DEBUGDATA, rbce);
    curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
  } else {
    // have to remove handler to re-enable standard verbosity
    curl_easy_setopt(curl, CURLOPT_DEBUGFUNCTION, NULL);
    curl_easy_setopt(curl, CURLOPT_DEBUGDATA, rbce);
    curl_easy_setopt(curl, CURLOPT_VERBOSE, (long)rbce->verbose);
  }

  rbce->has_ruby_io_callbacks =
    (!NIL_P(body_proc) || !NIL_P(header_proc) || !NIL_P(progress_proc) ||
     !NIL_P(debug_proc) || !NIL_P(rb_hash_aref(rbce->opts, sym_upload)) ||
     rbce->body_ruby_fallback || rbce->header_ruby_fallback) ? 1 : 0;
  if (rbce->attached_multi) {
    rb_curl_multi_sync_easy_callbacks((ruby_curl_multi *)rbce->attached_multi, rbce);
  }

  /* general opts */

  curl_easy_setopt(curl, CURLOPT_HEADER, rbce->header_in_body);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, rbce->follow_location);
  /* Unset: cap at 30, libcurl's default since 8.3.0. Passing curb's old
   * default of -1 made redirects unlimited on every libcurl version. */
  if (!rbce->max_redirs_set) {
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 30L);
  } else {
#if LIBCURL_VERSION_NUM == 0x081000
    /* Work around 8.16.0 regression that clamps -1 (infinite) to zero */
    if (rbce->max_redirs >= 0) {
      curl_easy_setopt(curl, CURLOPT_MAXREDIRS, rbce->max_redirs);
    }
#else
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, rbce->max_redirs);
#endif
  }

  curl_easy_setopt(curl, CURLOPT_HTTPPROXYTUNNEL,
                   public_policy_disables_proxy ? 0L : rbce->proxy_tunnel);
  curl_easy_setopt(curl, CURLOPT_FILETIME, rbce->fetch_file_time);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, (long)rbce->ssl_verify_peer);
  {
    CURLcode verify_host_rc = curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, rbce->ssl_verify_host ? 2L : 0L);
    if (verify_host_rc != CURLE_OK) {
      int has_ssl = 1;
#ifdef HAVE_CURL_VERSION_SSL
      curl_version_info_data *vinfo = curl_version_info(CURLVERSION_NOW);
      has_ssl = vinfo && (vinfo->features & CURL_VERSION_SSL);
#endif
      if (has_ssl || (verify_host_rc !=
#if LIBCURL_VERSION_NUM >= 0x071505
                      CURLE_UNKNOWN_OPTION
#else
                      CURLE_UNKNOWN_TELNET_OPTION
#endif
#ifdef HAVE_CURLE_NOT_BUILT_IN
                      && verify_host_rc != CURLE_NOT_BUILT_IN
#endif
          )) {
        raise_curl_easy_error_exception(verify_host_rc);
      }
    }
  }

  if ((rbce->use_netrc != Qnil) && (rbce->use_netrc != Qfalse)) {
    curl_easy_setopt(curl, CURLOPT_NETRC, CURL_NETRC_OPTIONAL);
  } else {
    curl_easy_setopt(curl, CURLOPT_NETRC, CURL_NETRC_IGNORED);
  }

  curl_easy_setopt(curl, CURLOPT_UNRESTRICTED_AUTH, rbce->unrestricted_auth);

#ifdef HAVE_CURLOPT_TIMEOUT_MS
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, rbce->timeout_ms);
#endif

#ifdef HAVE_CURLOPT_CONNECTTIMEOUT_MS
  if (rbce->connect_timeout_ms > 0) {
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)rbce->connect_timeout_ms);
  } else {
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)rbce->connect_timeout);
  }
#else
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)rbce->connect_timeout);
#endif
  curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, rbce->dns_cache_timeout);

  curl_easy_setopt(curl, CURLOPT_IGNORE_CONTENT_LENGTH, rbce->ignore_content_length);

  curl_easy_setopt(curl, CURLOPT_IPRESOLVE, rbce->resolve_mode);
#if HAVE_CURLOPT_HTTP_VERSION
  curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, rbce->http_version);
#endif


#if LIBCURL_VERSION_NUM >= 0x070a08
  curl_easy_setopt(curl, CURLOPT_FTP_RESPONSE_TIMEOUT, rbce->ftp_response_timeout);
#else
  if (rbce->ftp_response_timeout > 0) {
    rb_warn("Installed libcurl is too old to support ftp_response_timeout");
  }
#endif

  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, rbce->low_speed_limit);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, rbce->low_speed_time);

  curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE, rbce->max_recv_speed_large);
  curl_easy_setopt(curl, CURLOPT_MAX_SEND_SPEED_LARGE, rbce->max_send_speed_large);

  // Set up localport / proxy port
  // FIXME these won't get returned to default if they're unset Ruby
  if (rbce->proxy_port > 0) {
    curl_easy_setopt(curl, CURLOPT_PROXYPORT, rbce->proxy_port);
  }

  if (rbce->local_port > 0) {
#if LIBCURL_VERSION_NUM >= 0x070f02
    curl_easy_setopt(curl, CURLOPT_LOCALPORT, rbce->local_port);

    if (rbce->local_port_range > 0) {
      curl_easy_setopt(curl, CURLOPT_LOCALPORTRANGE, rbce->local_port_range);
    }
#else
    rb_warn("Installed libcurl is too old to support local_port");
#endif
  }

  if (rbce->proxy_type != -1) {
#if LIBCURL_VERSION_NUM >= 0x070a00
    if (rbce->proxy_type == -2) {
      rb_warn("Installed libcurl is too old to support the selected proxy type");
    } else {
      curl_easy_setopt(curl, CURLOPT_PROXYTYPE, rbce->proxy_type);
    }
  } else {
    curl_easy_setopt(curl, CURLOPT_PROXYTYPE, CURLPROXY_HTTP);
#else
    rb_warn("Installed libcurl is too old to support proxy_type");
#endif
  }

  /*
   * NOTE: we used to set CURLAUTH_ANY but see: http://curl.haxx.se/mail/lib-2015-06/0033.html
   */
  if (rbce->http_auth_types != 0) {
#if LIBCURL_VERSION_NUM >= 0x070a06
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, rbce->http_auth_types);
#else
    rb_warn("Installed libcurl is too old to support http_auth_types");
#endif
  }

  if (rbce->proxy_auth_types != 0) {
#if LIBCURL_VERSION_NUM >= 0x070a07
    curl_easy_setopt(curl, CURLOPT_PROXYAUTH, rbce->proxy_auth_types);
#else
    rb_warn("Installed libcurl is too old to support proxy_auth_types");
#endif
  }

  /* Set up HTTP cookie handling if necessary */
  /* Enable/attach cookie engine if requested, or implicitly via COOKIELIST usage */
  if (rbce->enable_cookies) {
    const char *cjar = curb_opt_ptr(rbce, sym_cookiejar, &opt_val);
    if (cjar) {
      curl_easy_setopt(curl, CURLOPT_COOKIEJAR, cjar);
      RB_GC_GUARD(opt_val);
    }

    const char *cfile = curb_opt_ptr(rbce, sym_cookiefile, &opt_val);
    if (cfile) {
      curl_easy_setopt(curl, CURLOPT_COOKIEFILE, cfile);
      RB_GC_GUARD(opt_val);
    } else {
      curl_easy_setopt(curl, CURLOPT_COOKIEFILE, ""); /* "" = magic to just enable */
    }
  } else if (rbce->cookielist_engine_enabled) {
    /* Ensure cookie engine is enabled even if enable_cookies? is false. */
    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
  }

  /* cookies= is applied after the HTTP headers below. */

  /* Set up HTTPS cert handling if necessary */
  {
    const char *cert = curb_opt_ptr(rbce, sym_cert, &opt_val);
    if (cert) {
      VALUE tmp = Qnil;
      curl_easy_setopt(curl, CURLOPT_SSLCERT, cert);
      RB_GC_GUARD(opt_val);
      const char *certtype = curb_opt_ptr(rbce, sym_certtype, &tmp);
      if (certtype) {
        curl_easy_setopt(curl, CURLOPT_SSLCERTTYPE, certtype);
        RB_GC_GUARD(tmp);
      }
      const char *certpass = curb_opt_ptr(rbce, sym_certpassword, &tmp);
      if (certpass) {
        curl_easy_setopt(curl, CURLOPT_SSLCERTPASSWD, certpass);
        RB_GC_GUARD(tmp);
      }
      const char *certkey = curb_opt_ptr(rbce, sym_cert_key, &tmp);
      if (certkey) {
        curl_easy_setopt(curl, CURLOPT_SSLKEY, certkey);
        RB_GC_GUARD(tmp);
      }
    }
  }

  {
    const char *cacert = curb_opt_ptr(rbce, sym_cacert, &opt_val);
    if (cacert) {
      curl_easy_setopt(curl, CURLOPT_CAINFO, cacert);
      RB_GC_GUARD(opt_val);
    }
#ifdef HAVE_CURL_CONFIG_CA
    else {
      curl_easy_setopt(curl, CURLOPT_CAINFO, CURL_CONFIG_CA);
    }
#endif
  }

#ifdef CURL_VERSION_SSL
  if (rbce->ssl_version > 0) {
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, rbce->ssl_version);
  }

  if (rbce->use_ssl > 0) {
    curl_easy_setopt(curl, CURB_FTPSSL, rbce->use_ssl);
  }
#else
  if (rbce->ssl_version > 0 || rbce->use_ssl > 0) {
    rb_warn("libcurl is not configured with SSL support");
  }
#endif

  if (rbce->ftp_filemethod > 0) {
    curl_easy_setopt(curl, CURLOPT_FTP_FILEMETHOD, rbce->ftp_filemethod);
  }

  /* Set the user-agent string if specified */
  {
    VALUE useragent = curb_easy_opt_string_sym(rbce, sym_useragent);
    if (!NIL_P(useragent)) {
      curb_check_header_line(useragent, "useragent");
      curl_easy_setopt(curl, CURLOPT_USERAGENT, RSTRING_PTR(useragent));
      RB_GC_GUARD(useragent);
    }
  }

  /* Setup can be rerun for safety-policy changes while a handle is attached.
   * Rebuild slist-backed options from Ruby opts instead of appending to stale
   * native lists. */
  ruby_curl_easy_clear_setup_lists(rbce);

  /* Setup HTTP headers if necessary */
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, NULL);

  {
    struct curl_slist *hdrs_tail = NULL;
    VALUE headers = rb_hash_aref(rbce->opts, sym_headers);
    if (!NIL_P(headers)) {
      curb_append_headers_collection(hdrs, &hdrs_tail, headers, 1, "HTTP header", "Failed to append to header list");
    }

    /* cookies=: libcurl sends CURLOPT_COOKIE to every host a redirect reaches,
     * but drops a custom Cookie header on cross-host redirects (7.83+). So
     * send it as a header, unless the cookie engine is on: libcurl would then
     * emit a second Cookie line, so CURLOPT_COOKIE is kept to merge them. */
    curl_easy_setopt(curl, CURLOPT_COOKIE, NULL);
    {
      VALUE cookies = curb_easy_opt_string_sym(rbce, sym_cookies);
      if (!NIL_P(cookies)) {
        curb_check_header_line(cookies, "cookies");
        if (rbce->enable_cookies || rbce->cookielist_engine_enabled) {
          curl_easy_setopt(curl, CURLOPT_COOKIE, RSTRING_PTR(cookies));
          RB_GC_GUARD(cookies);
        } else if (RSTRING_LEN(cookies) > 0 && !curb_slist_has_header(*hdrs, "Cookie")) {
          /* An explicit Cookie header already wins over cookies=, as before. */
          curb_append_cookie_header(hdrs, &hdrs_tail, cookies);
        }
      }
    }
  }

  if (*hdrs) {
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, *hdrs);
  }

#ifdef HAVE_CURLOPT_PROXYHEADER
  /* Setup HTTP proxy headers if necessary */
  curl_easy_setopt(curl, CURLOPT_PROXYHEADER, NULL);

  {
    struct curl_slist *phdrs_tail = NULL;
    VALUE proxy_headers = rb_hash_aref(rbce->opts, sym_proxy_headers);
    if (!NIL_P(proxy_headers)) {
      curb_append_headers_collection(phdrs, &phdrs_tail, proxy_headers, 0, "HTTP proxy header", "Failed to append to proxy header list");
      if (*phdrs) {
        curl_easy_setopt(curl, CURLOPT_PROXYHEADER, *phdrs);
      }
    }
  }
#endif

  /* Setup FTP commands if necessary */
  {
    VALUE ftp_commands = rb_hash_aref(rbce->opts, sym_ftp_commands);
    if (RB_TYPE_P(ftp_commands, T_ARRAY)) {
      curb_append_string_slist_array(cmds, ftp_commands, 1, "FTP command", "Failed to append to FTP command list");
    }
    if (*cmds) {
      curl_easy_setopt(curl, CURLOPT_QUOTE, *cmds);
    }
  }

#ifdef HAVE_CURLOPT_RESOLVE
  /* Setup resolve list if necessary */
  {
    VALUE resolve = rb_hash_aref(rbce->opts, sym_resolve);
    if (!NIL_P(resolve)) {
      if (RB_TYPE_P(resolve, T_ARRAY)) {
        curb_append_string_slist_array(rslv, resolve, 0, "resolve", "Failed to append to resolve list");
      } else {
        VALUE resolve_str = RB_TYPE_P(resolve, T_STRING) ? resolve : rb_obj_as_string(resolve);
        struct curl_slist *new_list = curl_slist_append(*rslv, StringValuePtr(resolve_str));
        RB_GC_GUARD(resolve_str);
        if (!new_list) {
          rb_raise(rb_eNoMemError, "Failed to append to resolve list");
        }
        *rslv = new_list;
      }
      if (*rslv) {
        curl_easy_setopt(curl, CURLOPT_RESOLVE, *rslv);
      }
    }
  }
#endif

#ifdef HAVE_CURLOPT_CONNECT_TO
  /* Setup connect-to list if necessary */
  {
    VALUE connect_to = rb_hash_aref(rbce->opts, sym_connect_to);
    if (!NIL_P(connect_to)) {
      if (RB_TYPE_P(connect_to, T_ARRAY)) {
        curb_append_string_slist_array(cnto, connect_to, 0, "connect_to", "Failed to append to connect-to list");
      } else {
        VALUE connect_to_str = RB_TYPE_P(connect_to, T_STRING) ? connect_to : rb_obj_as_string(connect_to);
        struct curl_slist *new_list = curl_slist_append(*cnto, StringValuePtr(connect_to_str));
        RB_GC_GUARD(connect_to_str);
        if (!new_list) {
          rb_raise(rb_eNoMemError, "Failed to append to connect-to list");
        }
        *cnto = new_list;
      }
      if (*cnto) {
        curl_easy_setopt(curl, CURLOPT_CONNECT_TO, *cnto);
      }
    }
  }
#endif

  return Qnil;
}

static VALUE ruby_curl_easy_leave_setup(VALUE arg) {
  ruby_curl_easy *rbce = (ruby_curl_easy *)arg;
  if (rbce) {
    rbce->setup_active = 0;
  }
  return ruby_curl_easy_leave_native(arg);
}

VALUE ruby_curl_easy_setup(ruby_curl_easy *rbce) {
  if (rbce->setup_active) {
    rb_raise(rb_eRuntimeError, "Cannot re-enter setup on a Curl::Easy handle");
  }
  ruby_curl_easy_enter_native(rbce);
  rbce->setup_active = 1;
  return rb_ensure(ruby_curl_easy_setup_body, (VALUE)rbce,
                   ruby_curl_easy_leave_setup, (VALUE)rbce);
}

static VALUE ruby_curl_easy_setup_self(VALUE self) {
  ruby_curl_easy *rbce;

  rbce = ruby_curl_easy_get_idle_handle(self);
  ruby_curl_easy_setup(rbce);

  return self;
}
/***********************************************
 *
 * Clean up a connection
 *
 * Always returns Qnil.
 */
VALUE ruby_curl_easy_cleanup( VALUE self, ruby_curl_easy *rbce ) {

  CURL *curl = rbce->curl;
  struct curl_slist *ftp_commands;
  struct curl_slist *resolve;
  struct curl_slist *connect_to;

  ruby_curl_easy_clear_headers_list(rbce);
  ruby_curl_easy_clear_proxy_headers_list(rbce);

  ftp_commands = rbce->curl_ftp_commands;
  if (ftp_commands) {
    ruby_curl_easy_clear_ftp_commands_list(rbce);
  }

  resolve = rbce->curl_resolve;
  if (resolve) {
    ruby_curl_easy_clear_resolve_list(rbce);
  }

  connect_to = rbce->curl_connect_to;
  if (connect_to) {
    ruby_curl_easy_clear_connect_to_list(rbce);
  }

  /* clean up a PUT request's curl options. */
  if (!rb_easy_nil("upload")) {
    rb_easy_del("upload"); // set the upload object to Qnil to let the GC clean up
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 0);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, NULL);
    curl_easy_setopt(curl, CURLOPT_READDATA, NULL);
#ifdef HAVE_CURLOPT_SEEKFUNCTION
    curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, NULL);
#endif
#ifdef HAVE_CURLOPT_SEEKDATA
    curl_easy_setopt(curl, CURLOPT_SEEKDATA, NULL);
#endif
    curl_easy_setopt(curl, CURLOPT_INFILESIZE, 0);
  }

  curb_easy_sync_gc_memory(rbce);

  // set values on cleanup to nil
  //rb_easy_del("multi");

  return Qnil;
}

struct easy_perform_request_restore_args {
  VALUE self;
  ruby_curl_easy *rbce;
  int clear_customrequest;
  int clear_nobody;
  int clear_postfields;
};

static VALUE perform_with_request_restore_body(VALUE argp) {
  struct easy_perform_request_restore_args *args = (struct easy_perform_request_restore_args *)argp;
  return rb_funcall(args->self, idPerform, 0);
}

static VALUE perform_with_request_restore_ensure(VALUE argp) {
  struct easy_perform_request_restore_args *args = (struct easy_perform_request_restore_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  CURL *curl = rbce ? rbce->curl : NULL;

  if (curl) {
    if (args->clear_nobody) {
      curl_easy_setopt(curl, CURLOPT_NOBODY, 0L);
    }
    if (args->clear_customrequest) {
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, NULL);
    }
    if (args->clear_postfields) {
      curl_easy_setopt(curl, CURLOPT_POST, 0L);
      clear_postfields(rbce);
      curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
      if (!NIL_P(rbce->opts)) {
        rb_hash_delete(rbce->opts, sym_postdata_buffer);
      }
    }
  }

  if (rbce) {
    ruby_curl_easy_leave_native((VALUE)rbce);
  }

  return Qnil;
}

static VALUE perform_with_request_restore(VALUE self,
                                          ruby_curl_easy *rbce,
                                          int clear_customrequest,
                                          int clear_nobody,
                                          int clear_postfields) {
  struct easy_perform_request_restore_args restore_args = {
    self,
    rbce,
    clear_customrequest,
    clear_nobody,
    clear_postfields
  };
  ruby_curl_easy_enter_native(rbce);
  return rb_ensure(perform_with_request_restore_body, (VALUE)&restore_args,
                   perform_with_request_restore_ensure, (VALUE)&restore_args);
}

/*
 * Common implementation of easy.http(verb) and easy.http_delete
 */
static VALUE ruby_curl_easy_perform_verb_str(VALUE self, const char *verb) {
  ruby_curl_easy *rbce;
  CURL *curl;

  rbce = ruby_curl_easy_get_idle_handle(self);
  curl = rbce->curl;

  memset(rbce->err_buf, 0, CURL_ERROR_SIZE);

  if (verb) curb_check_header_line_len(verb, (long)strlen(verb), "HTTP verb");

  /* Use method override and adjust related options for special verbs. */
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, verb);

  /* For HEAD, ensure no body is requested/downloaded, as some servers
   * include a Content-Length header which should not cause libcurl to
   * wait for a body that will never arrive. */
  int is_head = (verb && (
#ifdef _WIN32
    _stricmp(verb, "HEAD") == 0
#else
    strcasecmp(verb, "HEAD") == 0
#endif
  ));
  if (is_head) {
    curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 0L);
    curl_easy_setopt(curl, CURLOPT_POST, 0L);
  }

  return perform_with_request_restore(self, rbce, 1, is_head, 0);
}

/*
 * call-seq:
 *   easy.http(verb)
 *
 * Send an HTTP request with method set to verb, using the current options set for this Curl::Easy instance.
 * This method always returns true or raises an exception (defined under Curl::Err) on error.
 */
static VALUE ruby_curl_easy_perform_verb(VALUE self, VALUE verb) {
  VALUE str_verb;
  if (rb_type(verb) == T_STRING) {
    return ruby_curl_easy_perform_verb_str(self, StringValueCStr(verb));
  }
  else if (rb_respond_to(verb,rb_intern("to_s"))) {
    str_verb = rb_funcall(verb, rb_intern("to_s"), 0);
    return ruby_curl_easy_perform_verb_str(self, StringValueCStr(str_verb));
  }
  else {
    rb_raise(rb_eRuntimeError, "Invalid HTTP VERB, must response to 'to_s'");
  }
}

static VALUE call_easy_perform(VALUE self) {
  return rb_funcall(self, rb_intern("perform"), 0);
}

struct easy_form_perform_args {
  VALUE self;
  CURL *curl;
  int argc;
  VALUE *argv;
  struct curl_httppost *first;
  struct curl_httppost *last;
  int clear_customrequest;
  int form_set_on_curl;
  ruby_curl_form_string *strings;
  ruby_curl_easy *rbce;
};

struct easy_join_args {
  VALUE args_ary;
};

static VALUE join_easy_arguments_body(VALUE argp) {
  struct easy_join_args *args = (struct easy_join_args *)argp;
  return rb_funcall(args->args_ary, idJoin, 1, rbstrAmp);
}

static VALUE join_easy_arguments(ruby_curl_easy *rbce, VALUE args_ary) {
  struct easy_join_args args = { args_ary };

  ruby_curl_easy_enter_native(rbce);
  return rb_ensure(join_easy_arguments_body, (VALUE)&args,
                   ruby_curl_easy_leave_native, (VALUE)rbce);
}

static void append_multipart_form_argument(VALUE arg,
                                           struct curl_httppost **first,
                                           struct curl_httppost **last,
                                           ruby_curl_form_string **strings) {
  if (rb_obj_is_instance_of(arg, cCurlPostField)) {
    append_to_form(arg, first, last, strings);
  } else if (rb_type(arg) == T_ARRAY) {
    long j, argv_len = RARRAY_LEN(arg);
    for (j = 0; j < argv_len; ++j) {
      VALUE field = rb_ary_entry(arg, j);
      if (rb_obj_is_instance_of(field, cCurlPostField)) {
        append_to_form(field, first, last, strings);
      } else {
        rb_raise(eCurlErrInvalidPostField,
                 "You must use PostFields only with multipart form posts");
      }
    }
  } else {
    rb_raise(eCurlErrInvalidPostField,
             "You must use PostFields only with multipart form posts");
  }
}

static VALUE build_and_perform_multipart_form(VALUE argp) {
  struct easy_form_perform_args *args = (struct easy_form_perform_args *)argp;
  int i;
  ruby_curl_easy *rbce;

  rbce = ruby_curl_easy_get_handle(args->self);
  args->rbce = rbce;
  ruby_curl_easy_enter_native(rbce);
  rbce->multipart_building = 1;

  for (i = 0; i < args->argc; i++) {
    append_multipart_form_argument(args->argv[i], &args->first, &args->last, &args->strings);
  }

  curl_easy_setopt(args->curl, CURLOPT_POST, 0);
  curl_easy_setopt(args->curl, CURLOPT_HTTPPOST, args->first);
  args->form_set_on_curl = 1;
  rbce->multipart_form_active = 1;

  rbce->multipart_building = 0;
  return call_easy_perform(args->self);
}

static VALUE ensure_free_form_post(VALUE argp) {
  struct easy_form_perform_args *args = (struct easy_form_perform_args *)argp;
  ruby_curl_easy *rbce = args->rbce;
  CURL *curl = rbce ? rbce->curl : args->curl;

  if (rbce) rbce->multipart_building = 0;
  if (args->form_set_on_curl) {
    if (curl) {
      curl_easy_setopt(curl, CURLOPT_HTTPPOST, NULL);
    }
    if (rbce) {
      rbce->multipart_form_active = 0;
    }
  }
  if (curl && args->clear_customrequest) {
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, NULL);
  }
  if (args->first) {
    curl_formfree(args->first);
    args->first = NULL;
  }
  args->last = NULL;
  free_form_strings(args->strings);
  args->strings = NULL;
  if (rbce) ruby_curl_easy_leave_native((VALUE)rbce);
  return Qnil;
}

/*
 * call-seq:
 *   easy.http_post("url=encoded%20form%20data;and=so%20on") => true
 *   easy.http_post("url=encoded%20form%20data", "and=so%20on", ...) => true
 *   easy.http_post("url=encoded%20form%20data", Curl::PostField, "and=so%20on", ...) => true
 *   easy.http_post(Curl::PostField, Curl::PostField ..., Curl::PostField) => true
 *
 * POST the specified formdata to the currently configured URL using
 * the current options set for this Curl::Easy instance. This method
 * always returns true, or raises an exception (defined under
 * Curl::Err) on error.
 *
 * The Content-type of the POST is determined by the current setting
 * of multipart_form_post? , according to the following rules:
 * * When false (the default): the form will be POSTed with a
 *   content-type of 'application/x-www-form-urlencoded', and any of the
 *   four calling forms may be used.
 * * When true: the form will be POSTed with a content-type of
 *   'multipart/formdata'. Only the last calling form may be used,
 *   i.e. only PostField instances may be POSTed. In this mode,
 *   individual fields' content-types are recognised, and file upload
 *   fields are supported.
 *
 */
static VALUE ruby_curl_easy_perform_post(int argc, VALUE *argv, VALUE self) {
  ruby_curl_easy *rbce;
  CURL *curl;
  VALUE args_ary;

  rb_scan_args(argc, argv, "*", &args_ary);

  rbce = ruby_curl_easy_get_idle_handle(self);
  curl = rbce->curl;

  memset(rbce->err_buf, 0, CURL_ERROR_SIZE);

  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, NULL);

  if (rbce->multipart_form_post) {
    VALUE ret;
    struct easy_form_perform_args perform_args = { self, curl, argc, argv, NULL, NULL, 0, 0, NULL, NULL };
    ret = rb_ensure(build_and_perform_multipart_form, (VALUE)&perform_args, ensure_free_form_post, (VALUE)&perform_args);

    return ret;
  } else {
    VALUE post_body = Qnil;
    /* TODO: check for PostField.file and raise error before to_s fails */
    if ((post_body = join_easy_arguments(rbce, args_ary)) == Qnil) {
      rb_raise(eCurlErrError, "Failed to join arguments");
      return Qnil;
    } else {
      /* if the function call above returns an empty string because no additional arguments were passed this makes sure
         a previously set easy.post_body = "arg=foo&bar=bin"  will be honored */
      if( post_body != Qnil && rb_type(post_body) == T_STRING && RSTRING_LEN(post_body) > 0 ) {
        ruby_curl_easy_post_body_set(self, post_body);
      }

      /* if post body is not defined, set it so we enable POST header, even though the request body is empty */
      if( rb_easy_nil("postdata_buffer") ) {
        ruby_curl_easy_post_body_set(self, post_body);
      }

      return perform_with_request_restore(self, rbce, 1, 0, 0);
    }
  }
}

/*
 * call-seq:
 *   easy.http_patch("url=encoded%20form%20data;and=so%20on") => true
 *   easy.http_patch("url=encoded%20form%20data", "and=so%20on", ...) => true
 *   easy.http_patch("url=encoded%20form%20data", Curl::PostField, "and=so%20on", ...) => true
 *   easy.http_patch(Curl::PostField, Curl::PostField ..., Curl::PostField) => true
 *
 * PATCH the specified formdata to the currently configured URL using
 * the current options set for this Curl::Easy instance. This method
 * always returns true, or raises an exception (defined under
 * Curl::Err) on error.
 *
 * When multipart_form_post is true the multipart logic is used; otherwise,
 * the arguments are joined into a raw PATCH body.
 */
static VALUE ruby_curl_easy_perform_patch(int argc, VALUE *argv, VALUE self) {
  ruby_curl_easy *rbce;
  CURL *curl;
  VALUE args_ary;

  rb_scan_args(argc, argv, "*", &args_ary);
  rbce = ruby_curl_easy_get_idle_handle(self);
  curl = rbce->curl;

  /* Clear the error buffer */
  memset(rbce->err_buf, 0, CURL_ERROR_SIZE);

  if (rbce->multipart_form_post) {
    VALUE ret;
    /* Set custom HTTP method right before rb_ensure so errors always clear it. */
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
    struct easy_form_perform_args perform_args = { self, curl, argc, argv, NULL, NULL, 1, 0, NULL, NULL };
    ret = rb_ensure(build_and_perform_multipart_form, (VALUE)&perform_args, ensure_free_form_post, (VALUE)&perform_args);
    return ret;
  } else {
    /* Join arguments into a raw PATCH body */
    VALUE patch_body = join_easy_arguments(rbce, args_ary);
    if (patch_body == Qnil) {
      rb_raise(eCurlErrError, "Failed to join arguments");
      return Qnil;
    } else {
      if (rb_type(patch_body) == T_STRING && RSTRING_LEN(patch_body) > 0) {
        ruby_curl_easy_post_body_set(self, patch_body);
      }
      /* If postdata_buffer is still nil, set it so that the PATCH header is enabled */
      if (rb_easy_nil("postdata_buffer")) {
        ruby_curl_easy_post_body_set(self, patch_body);
      }
      curl_easy_setopt(rbce->curl, CURLOPT_CUSTOMREQUEST, "PATCH");
      return perform_with_request_restore(self, rbce, 1, 0, 1);
    }
  }
}

/*
 * call-seq:
 *   easy.http_put(data)                              => true
 *
 * PUT the supplied data to the currently configured URL using the
 * current options set for this Curl::Easy instance. This method always
 * returns true, or raises an exception (defined under Curl::Err) on error.
 */
static VALUE ruby_curl_easy_perform_put(int argc, VALUE *argv, VALUE self) {
  ruby_curl_easy *rbce;
  CURL *curl;
  VALUE args_ary;

  rb_scan_args(argc, argv, "*", &args_ary);
  rbce = ruby_curl_easy_get_idle_handle(self);
  curl = rbce->curl;

  memset(rbce->err_buf, 0, CURL_ERROR_SIZE);

  /* New: if no arguments were provided, treat as an empty PUT */
  if (RARRAY_LEN(args_ary) == 0) {
    /* Option 1: explicitly set an empty body */
    ruby_curl_easy_put_data_set(self, rb_str_new2(""));
  }
  /* If a single argument is given and it is a String or responds to read, use legacy behavior */
  else if (RARRAY_LEN(args_ary) == 1 &&
           (rb_type(rb_ary_entry(args_ary, 0)) == T_STRING ||
            rb_respond_to(rb_ary_entry(args_ary, 0), idRead))) {
    ruby_curl_easy_put_data_set(self, rb_ary_entry(args_ary, 0));
  }
  /* Otherwise, if multipart_form_post is true, use multipart logic */
  else if (rbce->multipart_form_post) {
    VALUE ret;
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    struct easy_form_perform_args perform_args = { self, curl, argc, argv, NULL, NULL, 1, 0, NULL, NULL };
    ret = rb_ensure(build_and_perform_multipart_form, (VALUE)&perform_args, ensure_free_form_post, (VALUE)&perform_args);
    return ret;
  }
  /* Fallback: join all arguments */
  else {
    VALUE post_body = join_easy_arguments(rbce, args_ary);
    if (post_body != Qnil && rb_type(post_body) == T_STRING &&
        RSTRING_LEN(post_body) > 0) {
      ruby_curl_easy_put_data_set(self, post_body);
    }
  }
  curl_easy_setopt(rbce->curl, CURLOPT_CUSTOMREQUEST, "PUT");
  return perform_with_request_restore(self, rbce, 1, 0, 0);
}


/* =================== DATA FUNCS =============== */

/*
 * call-seq:
 *   easy.body_str                                    => "response body"
 *
 * Return the response body from the previous call to +perform+. This
 * is populated by the default +on_body+ handler - if you supply
 * your own body handler, this string will be empty.
 */
static VALUE curb_materialize_native_buf(ruby_curl_easy *rbce,
                                         curb_native_buf *buf,
                                         char *active_flag,
                                         char *materialized_flag,
                                         char *ruby_fallback_flag,
                                         VALUE opt_key) {
  if (*active_flag && !*materialized_flag) {
    VALUE str;
    if (buf->len > (size_t)LONG_MAX) {
      rb_raise(rb_eRangeError, "Response buffer is too large for a Ruby String");
    }
    str = rb_str_new(buf->data ? buf->data : "", (long)buf->len);
    rb_hash_aset(rbce->opts, opt_key, str);
    *materialized_flag = 1;
    /* Free the native buffer immediately after copying so kept Curl::Easy
     * handles do not hold both the Ruby String and a duplicate C buffer. */
    curb_native_buf_free(buf);
    curb_easy_sync_gc_memory(rbce);
    /* If accessed while attached to a multi (before or during perform), route
     * subsequent default writes for this transfer directly to the materialized
     * Ruby String so live growth and FrozenError semantics match legacy
     * behavior, and ensure the multi keeps the GVL held while driving libcurl. */
    if (rbce->attached_multi || rb_curl_multi_easy_performing(rbce)) {
      *ruby_fallback_flag = 1;
      rbce->has_ruby_io_callbacks = 1;
      if (rbce->attached_multi) {
        rb_curl_multi_sync_easy_callbacks((ruby_curl_multi *)rbce->attached_multi, rbce);
      }
    }
    return str;
  }
  return rb_hash_aref(rbce->opts, opt_key);
}

static VALUE ruby_curl_easy_body_str_get(VALUE self) {
  /*
     TODO: can we force_encoding on the return here if we see charset=utf-8 in the content-type header?
     Content-Type: application/json; charset=utf-8
  */
  ruby_curl_easy *rbce;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  ruby_curl_easy_check_access(rbce);
  return curb_materialize_native_buf(rbce, &rbce->body_buf,
                                     &rbce->body_buf_active, &rbce->body_materialized,
                                     &rbce->body_ruby_fallback,
                                     sym_body_data);
}

/*
 * call-seq:
 *   easy.max_body_bytes = bytes_or_nil                  => bytes_or_nil
 *
 * Set an application-level cap for bytes accepted by the body write callback.
 * +nil+ or 0 clears the cap.
 */
static VALUE ruby_curl_easy_max_body_bytes_set(VALUE self, VALUE val) {
  ruby_curl_easy *rbce;
  long long limit;

  rbce = ruby_curl_easy_get_handle(self);

  if (NIL_P(val)) {
    rbce->max_body_bytes = 0;
    rbce->safety_mutation_seq++;
    return Qnil;
  }

  limit = NUM2LL(val);
  if (limit < 0) {
    rb_raise(rb_eArgError, "max_body_bytes must be greater than or equal to zero");
  }

  rbce->max_body_bytes = (curl_off_t)limit;
  rbce->safety_mutation_seq++;
  return limit == 0 ? val : LL2NUM(limit);
}

/*
 * call-seq:
 *   easy.max_body_bytes                                => bytes_or_nil
 */
static VALUE ruby_curl_easy_max_body_bytes_get(VALUE self) {
  ruby_curl_easy *rbce;

  rbce = ruby_curl_easy_get_handle(self);
  return rbce->max_body_bytes > 0 ? LL2NUM(rbce->max_body_bytes) : Qnil;
}

/*
 * call-seq:
 *   easy.header_str                                  => "response header"
 *
 * Return the response header from the previous call to +perform+. This
 * is populated by the default +on_header+ handler - if you supply
 * your own header handler, this string will be empty.
 */
static VALUE ruby_curl_easy_header_str_get(VALUE self) {
  ruby_curl_easy *rbce;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  ruby_curl_easy_check_access(rbce);
  return curb_materialize_native_buf(rbce, &rbce->header_buf,
                                     &rbce->header_buf_active, &rbce->header_materialized,
                                     &rbce->header_ruby_fallback,
                                     sym_header_data);
}


/* ============== LASTCONN INFO FUNCS ============ */

/*
 * call-seq:
 *   easy.last_effective_url                          => "http://some.url" or nil
 *
 * Retrieve the last effective URL used by this instance.
 * This is the URL used in the last +perform+ call,
 * and may differ from the value of easy.url.
 */
static VALUE ruby_curl_easy_last_effective_url_get(VALUE self) {
  ruby_curl_easy *rbce;
  char* url = NULL;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_EFFECTIVE_URL, &url);

  if (url && url[0]) {    // curl returns empty string if none
    return rb_str_new2(url);
  } else {
    return Qnil;
  }
}

/*
 * call-seq:
 *   easy.response_code                               => fixnum
 *
 * Retrieve the last received HTTP or FTP code. This will be zero
 * if no server response code has been received. Note that a proxy's
 * CONNECT response should be read with +http_connect_code+
 * and not this method.
 */
static VALUE ruby_curl_easy_response_code_get(VALUE self) {
  ruby_curl_easy *rbce;
  long code = 0;

  rbce = ruby_curl_easy_get_handle(self);
#ifdef HAVE_CURLINFO_RESPONSE_CODE
  CURB_GETINFO(rbce->curl, CURLINFO_RESPONSE_CODE, &code);
#else
  // old libcurl
  CURB_GETINFO(rbce->curl, CURLINFO_HTTP_CODE, &code);
#endif

  return LONG2NUM(code);
}

#if defined(HAVE_CURLINFO_PRIMARY_IP)
/*
 * call-seq:
 *   easy.primary_ip                                  => "xx.xx.xx.xx" or nil
 *
 *   Retrieve the resolved IP of the most recent connection
 *   done with this curl handle. This string may be  IPv6 if
 *   that's enabled. This feature requires curl 7.19.x and above
 */
static VALUE ruby_curl_easy_primary_ip_get(VALUE self) {
  ruby_curl_easy *rbce;
  char* ip = NULL;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_PRIMARY_IP, &ip);

  if (ip && ip[0]) {    // curl returns empty string if none
    return rb_str_new2(ip);
  } else {
    return Qnil;
  }
}
#endif

/*
 * call-seq:
 *   easy.http_connect_code                           => fixnum
 *
 * Retrieve the last received proxy response code to a CONNECT request.
 */
static VALUE ruby_curl_easy_http_connect_code_get(VALUE self) {
  ruby_curl_easy *rbce;
  long code = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_HTTP_CONNECTCODE, &code);

  return LONG2NUM(code);
}

/*
 * call-seq:
 *   easy.file_time                                   => fixnum
 *
 * Retrieve the remote time of the retrieved document (in number of
 * seconds since 1 jan 1970 in the GMT/UTC time zone). If you get -1,
 * it can be because of many reasons (unknown, the server hides it
 * or the server doesn't support the command that tells document time
 * etc) and the time of the document is unknown.
 *
 * Note that you must tell the server to collect this information
 * before the transfer is made, by setting +fetch_file_time?+ to true,
 * or you will unconditionally get a -1 back.
 *
 * This requires libcurl 7.5 or higher - otherwise -1 is unconditionally
 * returned.
 */
static VALUE ruby_curl_easy_file_time_get(VALUE self) {
#ifdef HAVE_CURLINFO_FILETIME
  ruby_curl_easy *rbce;
  long time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_FILETIME, &time);

  return LONG2NUM(time);
#else
  rb_warn("Installed libcurl is too old to support file_time");
  return LONG2NUM(0);
#endif
}

/*
 * call-seq:
 *   easy.total_time                                  => float
 *
 * Retrieve the total time in seconds for the previous transfer,
 * including name resolving, TCP connect etc.
 */
static VALUE ruby_curl_easy_total_time_get(VALUE self) {
  ruby_curl_easy *rbce;
  double time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_TOTAL_TIME, &time);

  return rb_float_new(time);
}

/*
 * call-seq:
 *   easy.name_lookup_time                            => float
 *
 * Retrieve the time, in seconds, it took from the start until the
 * name resolving was completed.
 */
static VALUE ruby_curl_easy_name_lookup_time_get(VALUE self) {
  ruby_curl_easy *rbce;
  double time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_NAMELOOKUP_TIME, &time);

  return rb_float_new(time);
}

/*
 * call-seq:
 *   easy.connect_time                                => float
 *
 * Retrieve the time, in seconds, it took from the start until the
 * connect to the remote host (or proxy) was completed.
 */
static VALUE ruby_curl_easy_connect_time_get(VALUE self) {
  ruby_curl_easy *rbce;
  double time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_CONNECT_TIME, &time);

  return rb_float_new(time);
}

/*
 * call-seq:
 *   easy.app_connect_time                         => float
 *
 * Retrieve the time, in seconds, it took from the start until the SSL/SSH
 * connect/handshake to the remote host was completed. This time is most often
 * very near to the pre transfer time, except for cases such as HTTP
 * pipelining where the pretransfer time can be delayed due to waits in line
 * for the pipeline and more.
 */
#if defined(HAVE_CURLINFO_APPCONNECT_TIME)
static VALUE ruby_curl_easy_app_connect_time_get(VALUE self) {
  ruby_curl_easy *rbce;
  double time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_APPCONNECT_TIME, &time);

  return rb_float_new(time);
}
#endif


/*
 * call-seq:
 *   easy.pre_transfer_time                           => float
 *
 * Retrieve the time, in seconds, it took from the start until the
 * file transfer is just about to begin. This includes all pre-transfer
 * commands and negotiations that are specific to the particular protocol(s)
 * involved.
 */
static VALUE ruby_curl_easy_pre_transfer_time_get(VALUE self) {
  ruby_curl_easy *rbce;
  double time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_PRETRANSFER_TIME, &time);

  return rb_float_new(time);
}

/*
 * call-seq:
 *   easy.start_transfer_time                         => float
 *
 * Retrieve the time, in seconds, it took from the start until the first byte
 * is just about to be transferred. This includes the +pre_transfer_time+ and
 * also the time the server needs to calculate the result.
 */
static VALUE ruby_curl_easy_start_transfer_time_get(VALUE self) {
  ruby_curl_easy *rbce;
  double time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_STARTTRANSFER_TIME, &time);

  return rb_float_new(time);
}

/*
 * call-seq:
 *   easy.redirect_time                               => float
 *
 * Retrieve the total time, in seconds, it took for all redirection steps
 * include name lookup, connect, pretransfer and transfer before final
 * transaction was started. +redirect_time+ contains the complete
 * execution time for multiple redirections.
 *
 * Requires libcurl 7.9.7 or higher, otherwise -1 is always returned.
 */
static VALUE ruby_curl_easy_redirect_time_get(VALUE self) {
#ifdef HAVE_CURLINFO_REDIRECT_TIME
  ruby_curl_easy *rbce;
  double time = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_REDIRECT_TIME, &time);

  return rb_float_new(time);
#else
  rb_warn("Installed libcurl is too old to support redirect_time");
  return rb_float_new(-1);
#endif
}

/*
 * call-seq:
 *   easy.redirect_count                            => integer
 *
 * Retrieve the total number of redirections that were actually followed.
 *
 * Requires libcurl 7.9.7 or higher, otherwise -1 is always returned.
 */
static VALUE ruby_curl_easy_redirect_count_get(VALUE self) {
#ifdef HAVE_CURLINFO_REDIRECT_COUNT
  ruby_curl_easy *rbce;
  long count = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_REDIRECT_COUNT, &count);

  return LONG2NUM(count);
#else
  rb_warn("Installed libcurl is too old to support redirect_count");
  return LONG2NUM(-1);
#endif

}

/*
 * call-seq:
 *   easy.redirect_url                               => "http://some.url" or nil
 *
 * Retrieve  the URL a redirect would take you to if you
 * would enable CURLOPT_FOLLOWLOCATION.
 *
 * Requires libcurl 7.18.2 or higher, otherwise -1 is always returned.
 */
static VALUE ruby_curl_easy_redirect_url_get(VALUE self) {
#ifdef HAVE_CURLINFO_REDIRECT_URL
  ruby_curl_easy *rbce;
  char* url = NULL;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_REDIRECT_URL, &url);

  if (url && url[0]) {    // curl returns empty string if none
    return rb_str_new2(url);
  } else {
    return Qnil;
  }
#else
  rb_warn("Installed libcurl is too old to support redirect_url");
  return LONG2NUM(-1);
#endif
}



/*
 * call-seq:
 *   easy.uploaded_bytes                              => float
 *
 * Retrieve the total amount of bytes that were uploaded in the
 * preceeding transfer.
 */
static VALUE ruby_curl_easy_uploaded_bytes_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

#ifdef HAVE_CURLINFO_SIZE_UPLOAD_T
  curl_off_t bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SIZE_UPLOAD_T, &bytes);
  return LL2NUM(bytes);
#else
  double bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SIZE_UPLOAD, &bytes);
  return rb_float_new(bytes);
#endif
}

/*
 * call-seq:
 *   easy.downloaded_bytes                            => float
 *
 * Retrieve the total amount of bytes that were downloaded in the
 * preceeding transfer.
 */
static VALUE ruby_curl_easy_downloaded_bytes_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

#ifdef HAVE_CURLINFO_SIZE_DOWNLOAD_T
  curl_off_t bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SIZE_DOWNLOAD_T, &bytes);
  return LL2NUM(bytes);
#else
  double bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SIZE_DOWNLOAD, &bytes);
  return rb_float_new(bytes);
#endif
}

/*
 * call-seq:
 *   easy.upload_speed                                => float
 *
 * Retrieve the average upload speed that curl measured for the
 * preceeding complete upload.
 */
static VALUE ruby_curl_easy_upload_speed_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

#ifdef HAVE_CURLINFO_SPEED_UPLOAD_T
  curl_off_t bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SPEED_UPLOAD_T, &bytes);
  return LL2NUM(bytes);
#else
  double bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SPEED_UPLOAD, &bytes);
  return rb_float_new(bytes);
#endif
}

/*
 * call-seq:
 *   easy.download_speed                              => float
 *
 * Retrieve the average download speed that curl measured for
 * the preceeding complete download.
 */
static VALUE ruby_curl_easy_download_speed_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

#ifdef HAVE_CURLINFO_SPEED_DOWNLOAD_T
  curl_off_t bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SPEED_DOWNLOAD_T, &bytes);
  return LL2NUM(bytes);
#else
  double bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_SPEED_DOWNLOAD, &bytes);
  return rb_float_new(bytes);
#endif
}

/*
 * call-seq:
 *   easy.header_size                                 => fixnum
 *
 * Retrieve the total size of all the headers received in the
 * preceeding transfer.
 */
static VALUE ruby_curl_easy_header_size_get(VALUE self) {
  ruby_curl_easy *rbce;
  long size = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_HEADER_SIZE, &size);

  return LONG2NUM(size);
}

/*
 * call-seq:
 *   easy.request_size                                => fixnum
 *
 * Retrieve the total size of the issued requests. This is so far
 * only for HTTP requests. Note that this may be more than one request
 * if +follow_location?+ is true.
 */
static VALUE ruby_curl_easy_request_size_get(VALUE self) {
  ruby_curl_easy *rbce;
  long size = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_REQUEST_SIZE, &size);

  return LONG2NUM(size);
}

/*
 * call-seq:
 *   easy.ssl_verify_result                           => integer
 *
 * Retrieve the result of the certification verification that was requested
 * (by setting +ssl_verify_peer?+ to +true+).
 */
static VALUE ruby_curl_easy_ssl_verify_result_get(VALUE self) {
  ruby_curl_easy *rbce;
  long result = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_SSL_VERIFYRESULT, &result);

  return LONG2NUM(result);
}

/* TODO CURLINFO_SSL_ENGINES

Pass the address of a 'struct curl_slist *' to receive a linked-list of OpenSSL crypto-engines supported.
Note that engines are normally implemented in separate dynamic libraries.
Hence not all the returned engines may be available at run-time.
NOTE: you must call curl_slist_free_all(3) on the list pointer once you're done with it, as libcurl will not free the data for you. (Added in 7.12.3)
*/

/*
 * call-seq:
 *   easy.downloaded_content_length                   => float
 *
 * Retrieve the content-length of the download. This is the value read
 * from the Content-Length: field.
 */
static VALUE ruby_curl_easy_downloaded_content_length_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

#ifdef HAVE_CURLINFO_CONTENT_LENGTH_DOWNLOAD_T
  curl_off_t bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &bytes);
  return LL2NUM(bytes);
#else
  double bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD, &bytes);
  return rb_float_new(bytes);
#endif
}

/*
 * call-seq:
 *   easy.uploaded_content_length                     => float
 *
 * Retrieve the content-length of the upload.
 */
static VALUE ruby_curl_easy_uploaded_content_length_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

#ifdef HAVE_CURLINFO_CONTENT_LENGTH_UPLOAD_T
  curl_off_t bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_CONTENT_LENGTH_UPLOAD_T, &bytes);
  return LL2NUM(bytes);
#else
  double bytes = 0;
  CURB_GETINFO(rbce->curl, CURLINFO_CONTENT_LENGTH_UPLOAD, &bytes);
  return rb_float_new(bytes);
#endif
}

/*
 * call-seq:
 *   easy.content_type                                => "content/type" or nil
 *
 * Retrieve the content-type of the downloaded object. This is the value read
 * from the Content-Type: field. If you get +nil+, it means that the server
 * didn't send a valid Content-Type header or that the protocol used doesn't
 * support this.
 */
static VALUE ruby_curl_easy_content_type_get(VALUE self) {
  ruby_curl_easy *rbce;
  char* type = NULL;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_CONTENT_TYPE, &type);

  if (type && type[0]) {    // curl returns empty string if none
    return rb_str_new2(type);
  } else {
    return Qnil;
  }
}


/* NOT REQUIRED?
CURLINFO_PRIVATE

Pass a pointer to a 'char *' to receive the pointer to the private data associated with the curl handle (set with the CURLOPT_PRIVATE option to curl_easy_setopt(3)). (Added in 7.10.3)
*/

/* TODO these will need constants setting up too for checking the bits.
 *
 * Alternatively, could return an object that wraps the long, and has
 * question methods to query the auth types. Could return long from to_i(nt)
 *
CURLINFO_HTTPAUTH_AVAIL

Pass a pointer to a long to receive a bitmask indicating the authentication method(s) available. The meaning of the bits is explained in the CURLOPT_HTTPAUTH option for curl_easy_setopt(3). (Added in 7.10.8)

CURLINFO_PROXYAUTH_AVAIL

Pass a pointer to a long to receive a bitmask indicating the authentication method(s) available for your proxy authentication. (Added in 7.10.8)
*/

/*
 * call-seq:
 *   easy.os_errno                                    => integer
 *
 * Retrieve the errno variable from a connect failure (requires
 * libcurl 7.12.2 or higher, otherwise 0 is always returned).
 */
static VALUE ruby_curl_easy_os_errno_get(VALUE self) {
#ifdef HAVE_CURLINFO_OS_ERRNO
  ruby_curl_easy *rbce;
  long result = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_OS_ERRNO, &result);

  return LONG2NUM(result);
#else
  rb_warn("Installed libcurl is too old to support os_errno");
  return LONG2NUM(0);
#endif
}

/*
 * call-seq:
 *   easy.num_connects                                => integer
 *
 * Retrieve the number of new connections libcurl had to create to achieve
 * the previous transfer (only the successful connects are counted).
 * Combined with +redirect_count+ you are able to know how many times libcurl
 * successfully reused existing connection(s) or not.
 *
 * See the Connection Options of curl_easy_setopt(3) to see how libcurl tries
 * to make persistent connections to save time.
 *
 * (requires libcurl 7.12.3 or higher, otherwise -1 is always returned).
 */
static VALUE ruby_curl_easy_num_connects_get(VALUE self) {
#ifdef HAVE_CURLINFO_NUM_CONNECTS
  ruby_curl_easy *rbce;
  long result = 0;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_NUM_CONNECTS, &result);

  return LONG2NUM(result);
#else
  rb_warn("Installed libcurl is too old to support num_connects");
  return LONG2NUM(-1);
#endif
}


/*
 * call-seq:
 *   easy.cookielist                                => cookielist
 *
 * Retrieves the cookies curl knows in an array of strings.
 * Returned strings are in Netscape cookiejar format or in Set-Cookie format.
 * Since 7.43.0 cookies in the Set-Cookie format without a domain name are not exported.
 *
 * To modify the cookie engine (add/replace/remove), use +easy.cookielist= string+
 * or +easy.set(:cookielist, string)+ with one of the following accepted inputs:
 * - A Set-Cookie style header string: "Set-Cookie: name=value; Domain=example.com; Path=/; Expires=..."
 * - One or more lines in Netscape cookie file format (tab-separated fields)
 * - Special commands: "ALL" (clear all), "SESS" (remove session cookies), "FLUSH" (write to jar), "RELOAD" (reload from file)
 *
 * @see https://curl.se/libcurl/c/CURLINFO_COOKIELIST.html option <code>CURLINFO_COOKIELIST</code> of 
 *   <code>curl_easy_getopt(3)</code> to see how libcurl behaves.
 * @note requires libcurl 7.14.1 or higher, otherwise +-1+ is always returned
 * @return [Array<String>, nil, -1] array of strings, or +nil+ if there are no cookies, or +-1+ if the libcurl version is too old
*/
static VALUE ruby_curl_easy_cookielist_get(VALUE self) {
#ifdef HAVE_CURLINFO_COOKIELIST
  ruby_curl_easy *rbce;
  struct curl_slist *cookies = NULL;
  struct curl_slist *cookie;
  VALUE rb_cookies;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_COOKIELIST, &cookies);
  if (!cookies)
    return Qnil;
  rb_cookies = rb_ary_new();
  for (cookie = cookies; cookie; cookie = cookie->next)
    rb_ary_push(rb_cookies, rb_str_new2(cookie->data));
  curl_slist_free_all(cookies);
  return rb_cookies;

#else
    rb_warn("Installed libcurl is too old to support cookielist");
    return INT2FIX(-1);
#endif
}


/* TODO this needs to be implemented. Could probably support CONNECT_ONLY by having this
 *      return an open Socket or something.
 *
CURLINFO_LASTSOCKET

Pass a pointer to a long to receive the last socket used by this curl session. If the socket is no longer valid, -1 is returned. When you finish working with the socket, you must call curl_easy_cleanup() as usual and let libcurl close the socket and cleanup other resources associated with the handle. This is typically used in combination with CURLOPT_CONNECT_ONLY. (Added in 7.15.2)
*/

/*
 * call-seq:
 *   easy.ftp_entry_path                                => "C:\ftp\root\" or nil
 *
 * Retrieve the path of the entry path. That is the initial path libcurl ended
 * up in when logging on to the remote FTP server. This returns +nil+ if
 * something is wrong.
 *
 * (requires libcurl 7.15.4 or higher, otherwise +nil+ is always returned).
 */
static VALUE ruby_curl_easy_ftp_entry_path_get(VALUE self) {
#ifdef HAVE_CURLINFO_FTP_ENTRY_PATH
  ruby_curl_easy *rbce;
  char* path = NULL;

  rbce = ruby_curl_easy_get_handle(self);
  CURB_GETINFO(rbce->curl, CURLINFO_FTP_ENTRY_PATH, &path);

  if (path && path[0]) {    // curl returns NULL or empty string if none
    return rb_str_new2(path);
  } else {
    return Qnil;
  }
#else
  rb_warn("Installed libcurl is too old to support ftp_entry_path");
  return Qnil;
#endif
}

/*
 * call-seq:
 *   easy.multi                                     => "#<Curl::Multi>"
 */
static VALUE ruby_curl_easy_multi_get(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);
  return rbce->multi;
}

/*
 * call-seq:
 *   easy.multi=multi                                    => "#<Curl::Multi>"
 */
static VALUE ruby_curl_easy_multi_set(VALUE self, VALUE multi) {
  ruby_curl_easy *rbce;
  VALUE old_multi;
  ruby_curl_multi *old_rbcm;
  CURLMcode result;
  rbce = ruby_curl_easy_get_idle_handle(self);
  if (rbce->callback_active) {
    rb_raise(rb_eRuntimeError, "Cannot reassign multi on an active curl handle during callback");
  }

  if (!NIL_P(multi) && rb_obj_is_kind_of(multi, cCurlMulti) != Qtrue) {
    rb_raise(rb_eTypeError, "expected Curl::Multi or nil");
  }

  old_multi = rbce->multi;
  if (old_multi == multi) {
    return rbce->multi;
  }

  old_rbcm = ruby_curl_multi_pointer_if_compatible(old_multi);
  if (old_rbcm) {
    result = rb_curl_multi_detach_easy(old_rbcm, rbce);
    if (result != CURLM_OK) {
      raise_curl_multi_error_exception(result);
    }
    rb_curl_multi_remove_request_reference(old_multi, self);
  }

  CURB_OBJ_WRITE(self, &rbce->multi, multi);
  return rbce->multi;
}

/*
 * call-seq:
 *   easy.last_result                                    => 0
 */
static VALUE ruby_curl_easy_last_result(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);
  return LONG2NUM(rbce->last_result);
}

/*
 * call-seq:
 *   easy.last_error                                     => "Error details" or nil
 */
static VALUE ruby_curl_easy_last_error(VALUE self) {
  ruby_curl_easy *rbce;
  rbce = ruby_curl_easy_get_handle(self);

  if (rbce->err_buf[0]) {    // curl returns NULL or empty string if none
    return rb_str_new2(rbce->err_buf);
  } else {
    return Qnil;
  }
}

/*
 * call-seq:
 *   easy.setopt(opt, val)  => val
 *
 * Initial access to libcurl curl_easy_setopt
 *
 * @param [Fixnum] opt The option to set, see +Curl::CURLOPT_*+ constants
 * @param [Object] val
 * @return [Object] val
 * @raise [TypeError] if the option is not supported
 * @note Some options - like url or cookie - aren't set directly throught +curl_easy_setopt+, but stored in the Ruby object state.
 * @note When +curl_easy_setopt+ is called, return value is not checked here.
 */
static long ruby_curl_easy_option_to_long(VALUE value) {
  if (value == Qtrue) {
    return 1L;
  }
  if (value == Qfalse) {
    return 0L;
  }
  if (FIXNUM_P(value)) {
    return FIX2LONG(value);
  }

  return NUM2LONG(rb_funcall(value, idToI, 0));
}

static VALUE ruby_curl_easy_set_opt(VALUE self, VALUE opt, VALUE val) {
  ruby_curl_easy *rbce;
  long option = NUM2LONG(opt);
  rb_io_t *open_f_ptr;

  rbce = ruby_curl_easy_get_handle(self);
  ruby_curl_easy_check_idle(rbce);

  switch (option) {
  /* BEHAVIOR OPTIONS */
  case CURLOPT_VERBOSE: {
    VALUE verbose = val;
    CURB_BOOLEAN_SETTER(ruby_curl_easy, verbose);
    } break;
  case CURLOPT_FOLLOWLOCATION: {
    rbce->follow_location = (val == Qnil || val == Qfalse) ? 0 : 1;
    rbce->safety_mutation_seq++;
    return val;
    } break;
  /* TODO: CALLBACK OPTIONS */
  /* TODO: ERROR OPTIONS */
  /* NETWORK OPTIONS */
  case CURLOPT_URL: {
    rb_hash_aset(rbce->opts, sym_url, val);
    rbce->safety_mutation_seq++;
    return val;
    } break;
  case CURLOPT_CUSTOMREQUEST:
    if (!NIL_P(val)) curb_check_header_line(StringValue(val), "custom request method");
    curl_easy_setopt(rbce->curl, CURLOPT_CUSTOMREQUEST, NIL_P(val) ? NULL : StringValueCStr(val));
    break;
  case CURLOPT_HTTP_VERSION: {
    long http_version = NIL_P(val) ? CURL_HTTP_VERSION_NONE : NUM2LONG(val);
    rbce->http_version = http_version;
    curl_easy_setopt(rbce->curl, CURLOPT_HTTP_VERSION, http_version);
    } break;
  case CURLOPT_PROXY: {
    rb_hash_aset(rbce->opts, sym_proxy_url, val);
    rbce->safety_mutation_seq++;
    return val;
    } break;
  case CURLOPT_INTERFACE: {
    VALUE interface_hm = val;
    CURB_OBJECT_HSETTER(ruby_curl_easy, interface_hm);
    } break;
  case CURLOPT_HEADER:
  case CURLOPT_NOPROGRESS:
  case CURLOPT_NOSIGNAL:
#ifdef HAVE_CURLOPT_PATH_AS_IS
  case CURLOPT_PATH_AS_IS:
#endif
#ifdef HAVE_CURLOPT_PIPEWAIT
  case CURLOPT_PIPEWAIT:
#endif
  case CURLOPT_HTTPGET:
  case CURLOPT_NOBODY: {
    curl_easy_setopt(rbce->curl, option, ruby_curl_easy_option_to_long(val));
    } break;
  case CURLOPT_POST: {
    curl_easy_setopt(rbce->curl, CURLOPT_POST, rb_type(val) == T_TRUE);
  } break;
  case CURLOPT_MAXCONNECTS: {
    curl_easy_setopt(rbce->curl, CURLOPT_MAXCONNECTS, NUM2LONG(val));
  } break;
  case CURLOPT_POSTFIELDS: {
    ruby_curl_easy_post_body_set_with_mode(self, val, 0);
  } break;
  case CURLOPT_USERPWD: {
    VALUE userpwd = val;
    CURB_OBJECT_HSETTER(ruby_curl_easy, userpwd);
    } break;
  case CURLOPT_PROXYUSERPWD: {
    VALUE proxypwd = val;
    CURB_OBJECT_HSETTER(ruby_curl_easy, proxypwd);
    } break;
#ifdef HAVE_CURLOPT_NOPROXY
  case CURLOPT_NOPROXY: {
    rb_hash_aset(rbce->opts, sym_noproxy, val);
    rbce->safety_mutation_seq++;
    return val;
    } break;
#endif
  case CURLOPT_COOKIE: {
    VALUE cookies = val;
    CURB_OBJECT_HSETTER(ruby_curl_easy, cookies);
    } break;
  case CURLOPT_COOKIEFILE: {
    VALUE cookiefile = val;
    CURB_OBJECT_HSETTER(ruby_curl_easy, cookiefile);
    } break;
  case CURLOPT_COOKIEJAR: {
    VALUE cookiejar = val;
    CURB_OBJECT_HSETTER(ruby_curl_easy, cookiejar);
    } break;
#ifdef HAVE_CURLOPT_REQUEST_TARGET
  case CURLOPT_REQUEST_TARGET: {
    /* Forward request-target directly to libcurl as a string. */
    if (!NIL_P(val)) curb_check_header_line(StringValue(val), "request target");
    curl_easy_setopt(rbce->curl, CURLOPT_REQUEST_TARGET, NIL_P(val) ? NULL : StringValueCStr(val));
    } break;
#endif
#ifdef HAVE_CURLOPT_DOH_URL
  case CURLOPT_DOH_URL: {
    rb_hash_aset(rbce->opts, sym_doh_url, val);
    curl_easy_setopt(rbce->curl, CURLOPT_DOH_URL, NIL_P(val) ? NULL : StringValueCStr(val));
    rbce->safety_mutation_seq++;
    } break;
#endif
  case CURLOPT_TCP_NODELAY: {
    curl_easy_setopt(rbce->curl, CURLOPT_TCP_NODELAY, NUM2LONG(val));
    } break;
  /* FTP-specific toggles */
#ifdef HAVE_CURLOPT_DIRLISTONLY
  case CURLOPT_DIRLISTONLY: {
    curl_easy_setopt(rbce->curl, CURLOPT_DIRLISTONLY, ruby_curl_easy_option_to_long(val));
    } break;
#endif
#ifdef HAVE_CURLOPT_FTPPORT
  case CURLOPT_FTPPORT:
    curl_easy_setopt(rbce->curl, CURLOPT_FTPPORT, NIL_P(val) ? NULL : StringValueCStr(val));
    break;
#endif
#ifdef HAVE_CURLOPT_APPEND
  case CURLOPT_APPEND:
    curl_easy_setopt(rbce->curl, CURLOPT_APPEND, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_USE_EPSV
  case CURLOPT_FTP_USE_EPSV:
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_USE_EPSV, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_USE_EPRT
  case CURLOPT_FTP_USE_EPRT:
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_USE_EPRT, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_USE_PRET
  case CURLOPT_FTP_USE_PRET:
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_USE_PRET, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_CREATE_MISSING_DIRS
  case CURLOPT_FTP_CREATE_MISSING_DIRS:
    rb_easy_set("ftp_create_missing_dirs", val);
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_CREATE_MISSING_DIRS, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_RESPONSE_TIMEOUT
  case CURLOPT_FTP_RESPONSE_TIMEOUT:
    rbce->ftp_response_timeout = ruby_curl_easy_option_to_long(val);
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_RESPONSE_TIMEOUT, rbce->ftp_response_timeout);
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_ALTERNATIVE_TO_USER
  case CURLOPT_FTP_ALTERNATIVE_TO_USER: {
    if (!NIL_P(val)) {
      VALUE cmd_str = StringValue(val);
      curb_check_header_line(cmd_str, "FTP alternative-to-user command");
      curl_easy_setopt(rbce->curl, CURLOPT_FTP_ALTERNATIVE_TO_USER, StringValueCStr(cmd_str));
      RB_GC_GUARD(cmd_str);
    } else {
      curl_easy_setopt(rbce->curl, CURLOPT_FTP_ALTERNATIVE_TO_USER, NULL);
    }
    } break;
#endif
#ifdef HAVE_CURLOPT_FTP_SKIP_PASV_IP
  case CURLOPT_FTP_SKIP_PASV_IP:
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_SKIP_PASV_IP, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTPSSLAUTH
  case CURLOPT_FTPSSLAUTH:
    curl_easy_setopt(rbce->curl, CURLOPT_FTPSSLAUTH, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_SSL_CCC
  case CURLOPT_FTP_SSL_CCC:
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_SSL_CCC, ruby_curl_easy_option_to_long(val));
    break;
#endif
#ifdef HAVE_CURLOPT_FTP_ACCOUNT
  case CURLOPT_FTP_ACCOUNT: {
    if (!NIL_P(val)) {
      VALUE acct_str = StringValue(val);
      curb_check_header_line(acct_str, "FTP account");
      curl_easy_setopt(rbce->curl, CURLOPT_FTP_ACCOUNT, StringValueCStr(acct_str));
      RB_GC_GUARD(acct_str);
    } else {
      curl_easy_setopt(rbce->curl, CURLOPT_FTP_ACCOUNT, NULL);
    }
    } break;
#endif
#ifdef HAVE_CURLOPT_FTP_FILEMETHOD
  case CURLOPT_FTP_FILEMETHOD:
    rbce->ftp_filemethod = ruby_curl_easy_option_to_long(val);
    curl_easy_setopt(rbce->curl, CURLOPT_FTP_FILEMETHOD, rbce->ftp_filemethod);
    break;
#endif
  case CURLOPT_RANGE: {
    if (!NIL_P(val)) {
      VALUE range_str = StringValue(val);
      curb_check_header_line(range_str, "Range header");
      curl_easy_setopt(rbce->curl, CURLOPT_RANGE, StringValueCStr(range_str));
      RB_GC_GUARD(range_str);
    } else {
      curl_easy_setopt(rbce->curl, CURLOPT_RANGE, NULL);
    }
    } break;
  case CURLOPT_RESUME_FROM: {
    curl_easy_setopt(rbce->curl, CURLOPT_RESUME_FROM, NUM2LONG(val));
    } break;
  case CURLOPT_FAILONERROR: {
    curl_easy_setopt(rbce->curl, CURLOPT_FAILONERROR, NUM2LONG(val));
    } break;
  case CURLOPT_SSL_CIPHER_LIST: {
    curl_easy_setopt(rbce->curl, CURLOPT_SSL_CIPHER_LIST, StringValueCStr(val));
    } break;
  case CURLOPT_FORBID_REUSE: {
    rbce->forbid_reuse = NUM2LONG(val);
    rbce->forbid_reuse_set = 1;
    curl_easy_setopt(rbce->curl, CURLOPT_FORBID_REUSE, rbce->forbid_reuse);
    } break;
#ifdef HAVE_CURLOPT_GSSAPI_DELEGATION
  case CURLOPT_GSSAPI_DELEGATION: {
    curl_easy_setopt(rbce->curl, CURLOPT_GSSAPI_DELEGATION, NUM2LONG(val));
    } break;
#endif
#ifdef HAVE_CURLOPT_UNIX_SOCKET_PATH
  case CURLOPT_UNIX_SOCKET_PATH: {
    rb_hash_aset(rbce->opts, rb_easy_hkey("unix_socket_path"), val);
    curl_easy_setopt(rbce->curl, CURLOPT_UNIX_SOCKET_PATH, NIL_P(val) ? NULL : StringValueCStr(val));
    rbce->safety_mutation_seq++;
    } break;
#endif
#ifdef HAVE_CURLOPT_DNS_SERVERS
  case CURLOPT_DNS_SERVERS: {
    rb_hash_aset(rbce->opts, sym_dns_servers, val);
    curl_easy_setopt(rbce->curl, CURLOPT_DNS_SERVERS, NIL_P(val) ? NULL : StringValueCStr(val));
    rbce->safety_mutation_seq++;
    } break;
#endif
#ifdef HAVE_CURLOPT_MAX_SEND_SPEED_LARGE
  case CURLOPT_MAX_SEND_SPEED_LARGE: {
    curl_easy_setopt(rbce->curl, CURLOPT_MAX_SEND_SPEED_LARGE, (curl_off_t) NUM2LL(val));
    } break;
#endif
#ifdef HAVE_CURLOPT_MAX_RECV_SPEED_LARGE
  case CURLOPT_MAX_RECV_SPEED_LARGE: {
    curl_easy_setopt(rbce->curl, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t) NUM2LL(val));
    } break;
#endif
#ifdef HAVE_CURLOPT_MAXFILESIZE
  case CURLOPT_MAXFILESIZE:
    curl_easy_setopt(rbce->curl, CURLOPT_MAXFILESIZE, NUM2LONG(val));
    break;
#endif
#ifdef HAVE_CURLOPT_MAXFILESIZE_LARGE
  case CURLOPT_MAXFILESIZE_LARGE:
    curl_easy_setopt(rbce->curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)NUM2LL(val));
    break;
#endif
#ifdef HAVE_CURLOPT_TCP_KEEPALIVE
  case CURLOPT_TCP_KEEPALIVE:
    curl_easy_setopt(rbce->curl, CURLOPT_TCP_KEEPALIVE, NUM2LONG(val));
    break;
  case CURLOPT_TCP_KEEPIDLE:
    curl_easy_setopt(rbce->curl, CURLOPT_TCP_KEEPIDLE, NUM2LONG(val));
    break;
  case CURLOPT_TCP_KEEPINTVL:
    curl_easy_setopt(rbce->curl, CURLOPT_TCP_KEEPINTVL, NUM2LONG(val));
    break;
#endif
#ifdef HAVE_CURLOPT_HAPROXYPROTOCOL
  case CURLOPT_HAPROXYPROTOCOL:
    curl_easy_setopt(rbce->curl, CURLOPT_HAPROXYPROTOCOL, NUM2LONG(val));
    break;
#endif
  case CURLOPT_STDERR: {
    // libcurl requires raw FILE pointer and this should be IO object in Ruby.
    // Tempfile or StringIO won't work.
    FILE *stderr_file;
    Check_Type(val, T_FILE);
    GetOpenFile(val, open_f_ptr);
    rb_io_check_writable(open_f_ptr);
    /* Hand libcurl a stream curb owns on a duplicate descriptor. Passing
     * the IO's own FILE* left libcurl writing through freed memory once the
     * caller closed the IO, including after Multi#add. */
#ifdef HAVE_RB_IO_DESCRIPTOR
    stderr_file = ruby_curl_easy_dup_stderr_file(rb_io_descriptor(val));
#else
    stderr_file = ruby_curl_easy_dup_stderr_file(open_f_ptr->fd);
#endif
    curl_easy_setopt(rbce->curl, CURLOPT_STDERR, stderr_file);
    ruby_curl_easy_close_stderr_file(rbce);
    rbce->stderr_file = stderr_file;
    /* Kept so completion can flush the caller's own buffered output. */
    rb_hash_aset(rbce->opts, sym_stderr_io, val);
    } break;
  case CURLOPT_PROTOCOLS:
  case CURLOPT_REDIR_PROTOCOLS: {
    CURLcode ecode = curl_easy_setopt(rbce->curl, option, NUM2LONG(val));
    if (ecode != CURLE_OK) {
      raise_curl_easy_error_exception(ecode);
    }
    if (option == CURLOPT_PROTOCOLS) rbce->protocols_set = 1;
    rbce->safety_mutation_seq++;
    } break;
#ifdef HAVE_CURLOPT_PROTOCOLS_STR
  case CURLOPT_PROTOCOLS_STR: {
    const char *protos = NIL_P(val) ? NULL : StringValueCStr(val);
    CURLcode ecode = curl_easy_setopt(rbce->curl, CURLOPT_PROTOCOLS_STR, protos);
    if (ecode != CURLE_OK) {
      raise_curl_easy_error_exception(ecode);
    }
    rbce->protocols_set = !NIL_P(val);
    rbce->safety_mutation_seq++;
    } break;
#endif
#ifdef HAVE_CURLOPT_REDIR_PROTOCOLS_STR
  case CURLOPT_REDIR_PROTOCOLS_STR: {
    const char *protos = NIL_P(val) ? NULL : StringValueCStr(val);
    CURLcode ecode = curl_easy_setopt(rbce->curl, CURLOPT_REDIR_PROTOCOLS_STR, protos);
    if (ecode != CURLE_OK) {
      raise_curl_easy_error_exception(ecode);
    }
    rbce->safety_mutation_seq++;
    } break;
#endif
#ifdef HAVE_CURLOPT_SSL_SESSIONID_CACHE
  case CURLOPT_SSL_SESSIONID_CACHE:
    curl_easy_setopt(rbce->curl, CURLOPT_SSL_SESSIONID_CACHE, NUM2LONG(val));
    break;
#endif
#ifdef HAVE_CURLOPT_COOKIELIST
  case CURLOPT_COOKIELIST: {
	/* Forward to libcurl */
	curl_easy_setopt(rbce->curl, CURLOPT_COOKIELIST, StringValueCStr(val));
	/* Track whether the cookie engine should be enabled for requests.
	 * According to libcurl docs, CURLOPT_COOKIELIST also enables the cookie engine
	 * when provided with a non-command string. Some environments may still require
	 * an explicit "enable" via CURLOPT_COOKIEFILE="" to send cookies on requests.
	 * We do that in the perform setup when this flag is set.
	 */
	if (RB_TYPE_P(val, T_STRING)) {
	  const char *s = StringValueCStr(val);
	  if (!(strcmp(s, "ALL") == 0 || strcmp(s, "SESS") == 0 || strcmp(s, "FLUSH") == 0 || strcmp(s, "RELOAD") == 0)) {
	    rbce->cookielist_engine_enabled = 1;
	  }
	} else {
	  /* Non-string values are unexpected; be conservative and do not enable. */
	}
  } break;
#endif
#ifdef HAVE_CURLOPT_PROXY_SSL_VERIFYHOST
  case CURLOPT_PROXY_SSL_VERIFYHOST:
    curl_easy_setopt(rbce->curl, CURLOPT_PROXY_SSL_VERIFYHOST, NUM2LONG(val));
    break;
#endif
#ifdef HAVE_CURLOPT_DOH_SSL_VERIFYPEER
  case CURLOPT_DOH_SSL_VERIFYPEER:
    curl_easy_setopt(rbce->curl, CURLOPT_DOH_SSL_VERIFYPEER, NUM2LONG(val));
    break;
#endif
#ifdef HAVE_CURLOPT_DOH_SSL_VERIFYHOST
  case CURLOPT_DOH_SSL_VERIFYHOST:
    curl_easy_setopt(rbce->curl, CURLOPT_DOH_SSL_VERIFYHOST, NUM2LONG(val));
    break;
#endif
#ifdef HAVE_CURLOPT_DOH_SSL_VERIFYSTATUS
  case CURLOPT_DOH_SSL_VERIFYSTATUS:
    curl_easy_setopt(rbce->curl, CURLOPT_DOH_SSL_VERIFYSTATUS, NUM2LONG(val));
    break;
#endif
#ifdef HAVE_CURLOPT_RESOLVE
  case CURLOPT_RESOLVE: {
    struct curl_slist *tail = NULL;
    ruby_curl_easy_clear_resolve_list(rbce);
    if (NIL_P(val)) {
      /* When nil is passed, we clear any previous resolve list */
      rbce->curl_resolve = NULL;
    } else if (TYPE(val) == T_ARRAY) {
      long i, len = RARRAY_LEN(val);
      for (i = 0; i < len; i++) {
        VALUE item = rb_ary_entry(val, i);
        if (!curb_slist_append_tail(&rbce->curl_resolve, &tail, StringValueCStr(item))) {
          ruby_curl_easy_clear_resolve_list(rbce);
          rb_raise(rb_eNoMemError, "Failed to append to resolve list");
        }
      }
    } else {
      /* If a single string is passed, use it directly */
      if (!curb_slist_append_tail(&rbce->curl_resolve, &tail, StringValueCStr(val))) {
        rb_raise(rb_eNoMemError, "Failed to create resolve list");
      }
    }
    rb_hash_aset(rbce->opts, sym_resolve, val);
    curl_easy_setopt(rbce->curl, CURLOPT_RESOLVE, rbce->curl_resolve);
    rbce->safety_mutation_seq++;
  } break;
#endif
#ifdef HAVE_CURLOPT_CONNECT_TO
  case CURLOPT_CONNECT_TO: {
    struct curl_slist *tail = NULL;
    ruby_curl_easy_clear_connect_to_list(rbce);
    if (NIL_P(val)) {
      rbce->curl_connect_to = NULL;
    } else if (TYPE(val) == T_ARRAY) {
      long i, len = RARRAY_LEN(val);
      for (i = 0; i < len; i++) {
        VALUE item = rb_ary_entry(val, i);
        if (!curb_slist_append_tail(&rbce->curl_connect_to, &tail, StringValueCStr(item))) {
          ruby_curl_easy_clear_connect_to_list(rbce);
          rb_raise(rb_eNoMemError, "Failed to append to connect-to list");
        }
      }
    } else {
      if (!curb_slist_append_tail(&rbce->curl_connect_to, &tail, StringValueCStr(val))) {
        rb_raise(rb_eNoMemError, "Failed to create connect-to list");
      }
    }
    rb_hash_aset(rbce->opts, sym_connect_to, val);
    curl_easy_setopt(rbce->curl, CURLOPT_CONNECT_TO, rbce->curl_connect_to);
    rbce->safety_mutation_seq++;
  } break;
#endif
  default:
    rb_raise(rb_eTypeError, "Curb unsupported option");
  }

  return val;
}

#ifdef HAVE_CURLOPT_FTP_CREATE_MISSING_DIRS
/*
 * call-seq:
 *   easy.ftp_create_missing_dirs = boolean_or_mode  => boolean_or_mode
 *
 * Configure whether libcurl creates missing directories for an FTP or SFTP
 * transfer. In addition to true and false, this accepts the
 * Curl::CURLFTP_CREATE_DIR_* mode constants when provided by libcurl.
 */
static VALUE ruby_curl_easy_ftp_create_missing_dirs_set(VALUE self, VALUE value) {
  return ruby_curl_easy_set_opt(
    self,
    LONG2NUM(CURLOPT_FTP_CREATE_MISSING_DIRS),
    value
  );
}

/*
 * call-seq:
 *   easy.ftp_create_missing_dirs  => boolean, number, or nil
 *
 * Return the configured missing-directory creation mode.
 */
static VALUE ruby_curl_easy_ftp_create_missing_dirs_get(VALUE self) {
  CURB_OBJECT_HGETTER(ruby_curl_easy, ftp_create_missing_dirs);
}
#endif

/*
 * call-seq:
 *   easy.getinfo(opt) => nil
 *
 * Iniital access to libcurl curl_easy_getinfo, remember getinfo doesn't return the same values as setopt
 *
 * @note This method is not implemented yet.
 * @param [Fixnum] code Constant +CURLINFO_*+ from libcurl
 * @return [nil]
 */
static VALUE ruby_curl_easy_get_opt(VALUE self, VALUE opt) {
  return Qnil;
}

/*
 * call-seq:
 *   easy.inspect                                     => "#<Curl::Easy http://google.com/>"
 */
static VALUE ruby_curl_easy_inspect(VALUE self) {
  char buf[64];
  ruby_curl_easy *rbce;
  TypedData_Get_Struct(self, ruby_curl_easy, &ruby_curl_easy_data_type, rbce);
  /* if we don't have a url set... we'll crash... */
  if( !rb_easy_nil("url") && rb_easy_type_check("url", T_STRING)) {
    VALUE url = rb_easy_get("url");
    size_t len = 13+((RSTRING_LEN(url) > 50) ? 50 : RSTRING_LEN(url));
    /* "#<Net::HTTP http://www.google.com/:80 open=false>" */
    memcpy(buf,"#<Curl::Easy ", 13);
    memcpy(buf+13,StringValueCStr(url), (len - 13));
    buf[len++] = '>';
    return rb_str_new(buf,len);
  }
  return rb_str_new2("#<Curl::Easy>");
}


/* ================== ESCAPING FUNCS ==============*/

struct curl_string_result {
  char *data;
  size_t length;
};

static VALUE curl_string_result_body(VALUE argp) {
  struct curl_string_result *args = (struct curl_string_result *)argp;
  if (args->length > LONG_MAX) rb_raise(rb_eRangeError, "URL conversion result is too large for a Ruby String");
  return rb_str_new(args->data, (long)args->length);
}

static VALUE curl_string_result_free(VALUE argp) {
  struct curl_string_result *args = (struct curl_string_result *)argp;
  curl_free(args->data);
  return Qnil;
}

static VALUE curl_string_result_to_ruby(char *data, size_t length) {
  struct curl_string_result args = { data, length };
  return rb_ensure(curl_string_result_body, (VALUE)&args,
                   curl_string_result_free, (VALUE)&args);
}

VALUE curb_escape_string(CURL *curl, VALUE str, VALUE error_class, const char *error_message) {
  int length = RSTRING_LENINT(str);
  char *result;
  if (!length) return rb_str_new("", 0);
#ifdef HAVE_CURL_EASY_ESCAPE
  result = curl_easy_escape(curl, RSTRING_PTR(str), length);
#else
  result = curl_escape(RSTRING_PTR(str), length);
#endif
  if (!result) rb_raise(error_class, "%s", error_message);
  return curl_string_result_to_ruby(result, strlen(result));
}

/*
 * call-seq:
 *   easy.escape("some text")                         => "some%20text"
 *
 * Convert the given input string to a URL encoded string and return
 * the result. All input characters that are not a-z, A-Z or 0-9 are
 * converted to their "URL escaped" version (%NN where NN is a
 * two-digit hexadecimal number).
 */
static VALUE ruby_curl_easy_escape(VALUE self, VALUE svalue) {
  ruby_curl_easy *rbce;
  VALUE str = svalue;

  rbce = ruby_curl_easy_get_handle(self);

  /* NOTE: make sure the value is a string; rb_obj_as_string always yields a
   * String, even if the object's to_s misbehaves and returns a non-String. */
  if( rb_type(str) != T_STRING ) { str = rb_obj_as_string(str); }

  return curb_escape_string(rbce->curl, str, eCurlErrError, "Failed to URL-encode string");
}

/*
 * call-seq:
 *   easy.unescape("some%20text")                     => "some text"
 *
 * Convert the given URL encoded input string to a "plain string" and return
 * the result. All input characters that are URL encoded (%XX where XX is a
 * two-digit hexadecimal number) are converted to their binary versions.
 */
static VALUE ruby_curl_easy_unescape(VALUE self, VALUE str) {
  ruby_curl_easy *rbce;
  int length;
#if (LIBCURL_VERSION_NUM >= 0x070f04)
  int rlen;
#endif
  char *result;

  rbce = ruby_curl_easy_get_handle(self);

  StringValue(str);
  length = RSTRING_LENINT(str);
  if (!length) return rb_str_new("", 0);

#if (LIBCURL_VERSION_NUM >= 0x070f04)
  result = curl_easy_unescape(rbce->curl, RSTRING_PTR(str), length, &rlen);
#else
  result = curl_unescape(RSTRING_PTR(str), length);
#endif

  if (!result) rb_raise(eCurlErrError, "Failed to URL-decode string");
#if (LIBCURL_VERSION_NUM < 0x070f04)
  return curl_string_result_to_ruby(result, strlen(result));
#else
  return curl_string_result_to_ruby(result, rlen);
#endif
}


/* ================= CLASS METHODS ==================*/

/*
 * call-seq:
 *   Curl::Easy.error(code)    => [ErrCode, String]
 *
 * translate an internal libcurl error to ruby error class
 */
static VALUE ruby_curl_easy_error_message(VALUE klass, VALUE code) {
  return rb_curl_easy_error(NUM2INT(code));
}

/* =================== INIT LIB =====================*/
// TODO: https://bugs.ruby-lang.org/issues/18007
void init_curb_easy() {
  idCall = rb_intern("call");
  idJoin = rb_intern("join");
  idRead = rb_intern("read");
  idSeek = rb_intern("seek");
  idToS = rb_intern("to_s");
  idToI = rb_intern("to_i");
  idPerform = rb_intern("perform");
  idDup = rb_intern("dup");
  idStat = rb_intern("stat");
  idSize = rb_intern("size");
  idNetworkPolicyNone = rb_intern("none");
  idNetworkPolicyPublic = rb_intern("public");

  sym_url = ID2SYM(rb_intern("url"));
  sym_doh_url = ID2SYM(rb_intern("doh_url"));
  sym_dns_servers = ID2SYM(rb_intern("dns_servers"));
  sym_allowed_hosts = ID2SYM(rb_intern("allowed_hosts"));
  sym_allowed_cidrs = ID2SYM(rb_intern("allowed_cidrs"));
  sym_interface_hm = ID2SYM(rb_intern("interface_hm"));
  sym_username = ID2SYM(rb_intern("username"));
  sym_password = ID2SYM(rb_intern("password"));
  sym_userpwd = ID2SYM(rb_intern("userpwd"));
  sym_proxy_url = ID2SYM(rb_intern("proxy_url"));
  sym_proxypwd = ID2SYM(rb_intern("proxypwd"));
  sym_noproxy = ID2SYM(rb_intern("noproxy"));
  sym_body_proc = ID2SYM(rb_intern("body_proc"));
  sym_body_data = ID2SYM(rb_intern("body_data"));
  sym_header_proc = ID2SYM(rb_intern("header_proc"));
  sym_header_data = ID2SYM(rb_intern("header_data"));
  sym_encoding = ID2SYM(rb_intern("encoding"));
  sym_progress_proc = ID2SYM(rb_intern("progress_proc"));
  sym_debug_proc = ID2SYM(rb_intern("debug_proc"));
  sym_upload = ID2SYM(rb_intern("upload"));
  sym_cookiejar = ID2SYM(rb_intern("cookiejar"));
  sym_cookiefile = ID2SYM(rb_intern("cookiefile"));
  sym_cookies = ID2SYM(rb_intern("cookies"));
  sym_cert = ID2SYM(rb_intern("cert"));
  sym_certtype = ID2SYM(rb_intern("certtype"));
  sym_certpassword = ID2SYM(rb_intern("certpassword"));
  sym_cert_key = ID2SYM(rb_intern("cert_key"));
  sym_cacert = ID2SYM(rb_intern("cacert"));
  sym_useragent = ID2SYM(rb_intern("useragent"));
  sym_headers = ID2SYM(rb_intern("headers"));
  sym_proxy_headers = ID2SYM(rb_intern("proxy_headers"));
  sym_ftp_commands = ID2SYM(rb_intern("ftp_commands"));
  sym_resolve = ID2SYM(rb_intern("resolve"));
  sym_connect_to = ID2SYM(rb_intern("connect_to"));
  sym_postdata_buffer = ID2SYM(rb_intern("postdata_buffer"));
  sym_stderr_io = ID2SYM(rb_intern("stderr_io"));

  rbstrAmp = rb_obj_freeze(rb_str_new2("&"));
  rb_global_variable(&rbstrAmp);
  str_content_length = rb_obj_freeze(rb_str_new2("Content-Length"));
  rb_global_variable(&str_content_length);
  str_expect = rb_obj_freeze(rb_str_new2("Expect"));
  rb_global_variable(&str_expect);
  str_transfer_encoding = rb_obj_freeze(rb_str_new2("Transfer-Encoding"));
  rb_global_variable(&str_transfer_encoding);

  cCurlEasy = rb_define_class_under(mCurl, "Easy", rb_cObject);

  /* Class methods */
  rb_define_alloc_func(cCurlEasy, ruby_curl_easy_allocate);
  rb_define_singleton_method(cCurlEasy, "error", ruby_curl_easy_error_message, 1);

  /* Initialize method */
  rb_define_method(cCurlEasy, "initialize", ruby_curl_easy_initialize, -1);

  /* Attributes for config next perform */
  rb_define_method(cCurlEasy, "url", ruby_curl_easy_url_get, 0);
  rb_define_method(cCurlEasy, "proxy_url", ruby_curl_easy_proxy_url_get, 0);
  rb_define_method(cCurlEasy, "http_version=", ruby_curl_easy_http_version_set, 1);
  rb_define_method(cCurlEasy, "http_version", ruby_curl_easy_http_version_get, 0);

  rb_define_method(cCurlEasy, "proxy_headers=", ruby_curl_easy_proxy_headers_set, 1);
  rb_define_method(cCurlEasy, "proxy_headers", ruby_curl_easy_proxy_headers_get, 0);

  rb_define_method(cCurlEasy, "headers=", ruby_curl_easy_headers_set, 1);
  rb_define_method(cCurlEasy, "headers", ruby_curl_easy_headers_get, 0);
  rb_define_method(cCurlEasy, "interface", ruby_curl_easy_interface_get, 0);
  rb_define_method(cCurlEasy, "userpwd", ruby_curl_easy_userpwd_get, 0);
  rb_define_method(cCurlEasy, "proxypwd", ruby_curl_easy_proxypwd_get, 0);
  rb_define_method(cCurlEasy, "cookies", ruby_curl_easy_cookies_get, 0);
  rb_define_method(cCurlEasy, "cookiefile", ruby_curl_easy_cookiefile_get, 0);
  rb_define_method(cCurlEasy, "cookiejar", ruby_curl_easy_cookiejar_get, 0);
  rb_define_method(cCurlEasy, "cert=", ruby_curl_easy_cert_set, 1);
  rb_define_method(cCurlEasy, "cert", ruby_curl_easy_cert_get, 0);
  rb_define_method(cCurlEasy, "cert_key=", ruby_curl_easy_cert_key_set, 1);
  rb_define_method(cCurlEasy, "cert_key", ruby_curl_easy_cert_key_get, 0);
  rb_define_method(cCurlEasy, "cacert=", ruby_curl_easy_cacert_set, 1);
  rb_define_method(cCurlEasy, "cacert", ruby_curl_easy_cacert_get, 0);
  rb_define_method(cCurlEasy, "certpassword=", ruby_curl_easy_certpassword_set, 1);
  rb_define_method(cCurlEasy, "certtype=", ruby_curl_easy_certtype_set, 1);
  rb_define_method(cCurlEasy, "certtype", ruby_curl_easy_certtype_get, 0);
  rb_define_method(cCurlEasy, "encoding=", ruby_curl_easy_encoding_set, 1);
  rb_define_method(cCurlEasy, "encoding", ruby_curl_easy_encoding_get, 0);
  rb_define_method(cCurlEasy, "useragent=", ruby_curl_easy_useragent_set, 1);
  rb_define_method(cCurlEasy, "useragent", ruby_curl_easy_useragent_get, 0);
  rb_define_method(cCurlEasy, "post_body=", ruby_curl_easy_post_body_set, 1);
  rb_define_method(cCurlEasy, "post_body", ruby_curl_easy_post_body_get, 0);
  rb_define_method(cCurlEasy, "put_data=", ruby_curl_easy_put_data_set, 1);
  rb_define_method(cCurlEasy, "ftp_commands=", ruby_curl_easy_ftp_commands_set, 1);
  rb_define_method(cCurlEasy, "ftp_commands", ruby_curl_easy_ftp_commands_get, 0);
  rb_define_method(cCurlEasy, "resolve=", ruby_curl_easy_resolve_set, 1);
  rb_define_method(cCurlEasy, "resolve", ruby_curl_easy_resolve_get, 0);
  rb_define_method(cCurlEasy, "connect_to=", ruby_curl_easy_connect_to_set, 1);
  rb_define_method(cCurlEasy, "connect_to", ruby_curl_easy_connect_to_get, 0);
  rb_define_method(cCurlEasy, "doh_url=", ruby_curl_easy_doh_url_set, 1);
  rb_define_method(cCurlEasy, "doh_url", ruby_curl_easy_doh_url_get, 0);
#ifdef HAVE_CURLOPT_DNS_SERVERS
  rb_define_method(cCurlEasy, "dns_servers", ruby_curl_easy_dns_servers_get, 0);
#endif
  rb_define_method(cCurlEasy, "allowed_cidrs=", ruby_curl_easy_allowed_cidrs_set, 1);
  rb_define_method(cCurlEasy, "allowed_cidrs", ruby_curl_easy_allowed_cidrs_get, 0);
  rb_define_method(cCurlEasy, "allowed_hosts=", ruby_curl_easy_allowed_hosts_set, 1);
  rb_define_method(cCurlEasy, "allowed_hosts", ruby_curl_easy_allowed_hosts_get, 0);
  rb_define_private_method(cCurlEasy, "__curb_apply_normalized_allowed_cidrs=", ruby_curl_easy_apply_normalized_allowed_cidrs_set, 1);
  rb_define_private_method(cCurlEasy, "__curb_apply_normalized_allowed_hosts=", ruby_curl_easy_apply_normalized_allowed_hosts_set, 1);
  rb_define_private_method(cCurlEasy, "__curb_safety_mutation_seq", ruby_curl_easy_safety_mutation_seq_get, 0);
  rb_define_private_method(cCurlEasy, "__curb_safety_policy_version", ruby_curl_easy_safety_policy_version_get, 0);

  rb_define_method(cCurlEasy, "local_port=", ruby_curl_easy_local_port_set, 1);
  rb_define_method(cCurlEasy, "local_port", ruby_curl_easy_local_port_get, 0);
  rb_define_method(cCurlEasy, "local_port_range=", ruby_curl_easy_local_port_range_set, 1);
  rb_define_method(cCurlEasy, "local_port_range", ruby_curl_easy_local_port_range_get, 0);
  rb_define_method(cCurlEasy, "proxy_port=", ruby_curl_easy_proxy_port_set, 1);
  rb_define_method(cCurlEasy, "proxy_port", ruby_curl_easy_proxy_port_get, 0);
  rb_define_method(cCurlEasy, "proxy_type=", ruby_curl_easy_proxy_type_set, 1);
  rb_define_method(cCurlEasy, "proxy_type", ruby_curl_easy_proxy_type_get, 0);
  rb_define_method(cCurlEasy, "http_auth_types=", ruby_curl_easy_http_auth_types_set, -1);
  rb_define_method(cCurlEasy, "http_auth_types", ruby_curl_easy_http_auth_types_get, 0);
  rb_define_method(cCurlEasy, "proxy_auth_types=", ruby_curl_easy_proxy_auth_types_set, -1);
  rb_define_method(cCurlEasy, "proxy_auth_types", ruby_curl_easy_proxy_auth_types_get, 0);
  rb_define_method(cCurlEasy, "max_redirects=", ruby_curl_easy_max_redirects_set, 1);
  rb_define_method(cCurlEasy, "max_redirects", ruby_curl_easy_max_redirects_get, 0);
  rb_define_method(cCurlEasy, "timeout=", ruby_curl_easy_timeout_set, 1);
  rb_define_method(cCurlEasy, "timeout", ruby_curl_easy_timeout_get, 0);
  rb_define_method(cCurlEasy, "timeout_ms=", ruby_curl_easy_timeout_ms_set, 1);
  rb_define_method(cCurlEasy, "timeout_ms", ruby_curl_easy_timeout_ms_get, 0);
  rb_define_method(cCurlEasy, "connect_timeout=", ruby_curl_easy_connect_timeout_set, 1);
  rb_define_method(cCurlEasy, "connect_timeout", ruby_curl_easy_connect_timeout_get, 0);
  rb_define_method(cCurlEasy, "connect_timeout_ms=", ruby_curl_easy_connect_timeout_ms_set, 1);
  rb_define_method(cCurlEasy, "connect_timeout_ms", ruby_curl_easy_connect_timeout_ms_get, 0);
  rb_define_method(cCurlEasy, "dns_cache_timeout=", ruby_curl_easy_dns_cache_timeout_set, 1);
  rb_define_method(cCurlEasy, "dns_cache_timeout", ruby_curl_easy_dns_cache_timeout_get, 0);
  rb_define_method(cCurlEasy, "ftp_response_timeout=", ruby_curl_easy_ftp_response_timeout_set, 1);
  rb_define_method(cCurlEasy, "ftp_response_timeout", ruby_curl_easy_ftp_response_timeout_get, 0);
#ifdef HAVE_CURLOPT_FTP_CREATE_MISSING_DIRS
  rb_define_method(cCurlEasy, "ftp_create_missing_dirs=", ruby_curl_easy_ftp_create_missing_dirs_set, 1);
  rb_define_method(cCurlEasy, "ftp_create_missing_dirs", ruby_curl_easy_ftp_create_missing_dirs_get, 0);
#endif
  rb_define_method(cCurlEasy, "low_speed_limit=", ruby_curl_easy_low_speed_limit_set, 1);
  rb_define_method(cCurlEasy, "low_speed_limit", ruby_curl_easy_low_speed_limit_get, 0);
  rb_define_method(cCurlEasy, "low_speed_time=", ruby_curl_easy_low_speed_time_set, 1);
  rb_define_method(cCurlEasy, "low_speed_time", ruby_curl_easy_low_speed_time_get, 0);
  rb_define_method(cCurlEasy, "max_send_speed_large=", ruby_curl_easy_max_send_speed_large_set, 1);
  rb_define_method(cCurlEasy, "max_send_speed_large", ruby_curl_easy_max_send_speed_large_get, 0);
  rb_define_method(cCurlEasy, "max_recv_speed_large=", ruby_curl_easy_max_recv_speed_large_set, 1);
  rb_define_method(cCurlEasy, "max_recv_speed_large", ruby_curl_easy_max_recv_speed_large_get, 0);
  rb_define_method(cCurlEasy, "ssl_version=", ruby_curl_easy_ssl_version_set, 1);
  rb_define_method(cCurlEasy, "ssl_version", ruby_curl_easy_ssl_version_get, 0);
  rb_define_method(cCurlEasy, "use_ssl=", ruby_curl_easy_use_ssl_set, 1);
  rb_define_method(cCurlEasy, "use_ssl", ruby_curl_easy_use_ssl_get, 0);
  rb_define_method(cCurlEasy, "ftp_filemethod=", ruby_curl_easy_ftp_filemethod_set, 1);
  rb_define_method(cCurlEasy, "ftp_filemethod", ruby_curl_easy_ftp_filemethod_get, 0);

  rb_define_method(cCurlEasy, "username=", ruby_curl_easy_username_set, 1);
  rb_define_method(cCurlEasy, "username", ruby_curl_easy_username_get, 0);
  rb_define_method(cCurlEasy, "password=", ruby_curl_easy_password_set, 1);
  rb_define_method(cCurlEasy, "password", ruby_curl_easy_password_get, 0);

  rb_define_method(cCurlEasy, "proxy_tunnel=", ruby_curl_easy_proxy_tunnel_set, 1);
  rb_define_method(cCurlEasy, "proxy_tunnel?", ruby_curl_easy_proxy_tunnel_q, 0);
  rb_define_method(cCurlEasy, "fetch_file_time=", ruby_curl_easy_fetch_file_time_set, 1);
  rb_define_method(cCurlEasy, "fetch_file_time?", ruby_curl_easy_fetch_file_time_q, 0);
  rb_define_method(cCurlEasy, "ssl_verify_peer=", ruby_curl_easy_ssl_verify_peer_set, 1);
  rb_define_method(cCurlEasy, "ssl_verify_peer?", ruby_curl_easy_ssl_verify_peer_q, 0);
  rb_define_method(cCurlEasy, "ssl_verify_host_integer=", ruby_curl_easy_ssl_verify_host_set, 1);
  rb_define_method(cCurlEasy, "ssl_verify_host", ruby_curl_easy_ssl_verify_host_get, 0);
  rb_define_method(cCurlEasy, "header_in_body=", ruby_curl_easy_header_in_body_set, 1);
  rb_define_method(cCurlEasy, "header_in_body?", ruby_curl_easy_header_in_body_q, 0);
  rb_define_method(cCurlEasy, "use_netrc=", ruby_curl_easy_use_netrc_set, 1);
  rb_define_method(cCurlEasy, "use_netrc?", ruby_curl_easy_use_netrc_q, 0);
  rb_define_method(cCurlEasy, "follow_location?", ruby_curl_easy_follow_location_q, 0);
  rb_define_method(cCurlEasy, "autoreferer=", ruby_curl_easy_autoreferer_set, 1);
  rb_define_method(cCurlEasy, "unrestricted_auth=", ruby_curl_easy_unrestricted_auth_set, 1);
  rb_define_method(cCurlEasy, "unrestricted_auth?", ruby_curl_easy_unrestricted_auth_q, 0);
  rb_define_method(cCurlEasy, "verbose=", ruby_curl_easy_verbose_set, 1);
  rb_define_method(cCurlEasy, "verbose?", ruby_curl_easy_verbose_q, 0);
  rb_define_method(cCurlEasy, "multipart_form_post=", ruby_curl_easy_multipart_form_post_set, 1);
  rb_define_method(cCurlEasy, "multipart_form_post?", ruby_curl_easy_multipart_form_post_q, 0);
  rb_define_method(cCurlEasy, "enable_cookies=", ruby_curl_easy_enable_cookies_set, 1);
  rb_define_method(cCurlEasy, "enable_cookies?", ruby_curl_easy_enable_cookies_q, 0);
  rb_define_method(cCurlEasy, "ignore_content_length=", ruby_curl_easy_ignore_content_length_set, 1);
  rb_define_method(cCurlEasy, "ignore_content_length?", ruby_curl_easy_ignore_content_length_q, 0);
  rb_define_method(cCurlEasy, "resolve_mode", ruby_curl_easy_resolve_mode, 0);
  rb_define_method(cCurlEasy, "resolve_mode=", ruby_curl_easy_resolve_mode_set, 1);
  rb_define_method(cCurlEasy, "network_policy", ruby_curl_easy_network_policy_get, 0);
  rb_define_method(cCurlEasy, "network_policy=", ruby_curl_easy_network_policy_set, 1);

  rb_define_method(cCurlEasy, "on_body", ruby_curl_easy_on_body_set, -1);
  rb_define_method(cCurlEasy, "on_header", ruby_curl_easy_on_header_set, -1);
  rb_define_method(cCurlEasy, "on_progress", ruby_curl_easy_on_progress_set, -1);
  rb_define_method(cCurlEasy, "on_debug", ruby_curl_easy_on_debug_set, -1);
  rb_define_method(cCurlEasy, "on_success", ruby_curl_easy_on_success_set, -1);
  rb_define_method(cCurlEasy, "on_failure", ruby_curl_easy_on_failure_set, -1);
  rb_define_method(cCurlEasy, "on_missing", ruby_curl_easy_on_missing_set, -1);
  rb_define_method(cCurlEasy, "on_redirect", ruby_curl_easy_on_redirect_set, -1);
  rb_define_method(cCurlEasy, "on_complete", ruby_curl_easy_on_complete_set, -1);

  rb_define_method(cCurlEasy, "http", ruby_curl_easy_perform_verb, 1);
  rb_define_method(cCurlEasy, "http_post", ruby_curl_easy_perform_post, -1);
  rb_define_method(cCurlEasy, "http_put", ruby_curl_easy_perform_put, -1);
  rb_define_method(cCurlEasy, "http_patch", ruby_curl_easy_perform_patch, -1);

  /* Post-perform info methods */
  rb_define_method(cCurlEasy, "body_str", ruby_curl_easy_body_str_get, 0);
  rb_define_method(cCurlEasy, "max_body_bytes=", ruby_curl_easy_max_body_bytes_set, 1);
  rb_define_method(cCurlEasy, "max_body_bytes", ruby_curl_easy_max_body_bytes_get, 0);
  rb_define_method(cCurlEasy, "header_str", ruby_curl_easy_header_str_get, 0);

  rb_define_method(cCurlEasy, "last_effective_url", ruby_curl_easy_last_effective_url_get, 0);
  rb_define_method(cCurlEasy, "response_code", ruby_curl_easy_response_code_get, 0);
  rb_define_method(cCurlEasy, "code", ruby_curl_easy_response_code_get, 0);
#if defined(HAVE_CURLINFO_PRIMARY_IP)
  rb_define_method(cCurlEasy, "primary_ip", ruby_curl_easy_primary_ip_get, 0);
#endif
  rb_define_method(cCurlEasy, "http_connect_code", ruby_curl_easy_http_connect_code_get, 0);
  rb_define_method(cCurlEasy, "file_time", ruby_curl_easy_file_time_get, 0);
  rb_define_method(cCurlEasy, "total_time", ruby_curl_easy_total_time_get, 0);
  rb_define_method(cCurlEasy, "name_lookup_time", ruby_curl_easy_name_lookup_time_get, 0);
  rb_define_method(cCurlEasy, "connect_time", ruby_curl_easy_connect_time_get, 0);
#if defined(HAVE_CURLINFO_APPCONNECT_TIME)
  rb_define_method(cCurlEasy, "app_connect_time", ruby_curl_easy_app_connect_time_get, 0);
#endif
  rb_define_method(cCurlEasy, "pre_transfer_time", ruby_curl_easy_pre_transfer_time_get, 0);
  rb_define_method(cCurlEasy, "start_transfer_time", ruby_curl_easy_start_transfer_time_get, 0);
  rb_define_method(cCurlEasy, "redirect_time", ruby_curl_easy_redirect_time_get, 0);
  rb_define_method(cCurlEasy, "redirect_count", ruby_curl_easy_redirect_count_get, 0);
  rb_define_method(cCurlEasy, "redirect_url", ruby_curl_easy_redirect_url_get, 0);
  rb_define_method(cCurlEasy, "downloaded_bytes", ruby_curl_easy_downloaded_bytes_get, 0);
  rb_define_method(cCurlEasy, "uploaded_bytes", ruby_curl_easy_uploaded_bytes_get, 0);
  rb_define_method(cCurlEasy, "download_speed", ruby_curl_easy_download_speed_get, 0);
  rb_define_method(cCurlEasy, "upload_speed", ruby_curl_easy_upload_speed_get, 0);
  rb_define_method(cCurlEasy, "header_size", ruby_curl_easy_header_size_get, 0);
  rb_define_method(cCurlEasy, "request_size", ruby_curl_easy_request_size_get, 0);
  rb_define_method(cCurlEasy, "ssl_verify_result", ruby_curl_easy_ssl_verify_result_get, 0);
  rb_define_method(cCurlEasy, "downloaded_content_length", ruby_curl_easy_downloaded_content_length_get, 0);
  rb_define_method(cCurlEasy, "uploaded_content_length", ruby_curl_easy_uploaded_content_length_get, 0);
  rb_define_method(cCurlEasy, "content_type", ruby_curl_easy_content_type_get, 0);
  rb_define_method(cCurlEasy, "os_errno", ruby_curl_easy_os_errno_get, 0);
  rb_define_method(cCurlEasy, "num_connects", ruby_curl_easy_num_connects_get, 0);
  rb_define_method(cCurlEasy, "cookielist", ruby_curl_easy_cookielist_get, 0);
  rb_define_method(cCurlEasy, "ftp_entry_path", ruby_curl_easy_ftp_entry_path_get, 0);

  rb_define_method(cCurlEasy, "close", ruby_curl_easy_close, 0);
  rb_define_method(cCurlEasy, "reset", ruby_curl_easy_reset, 0);

  /* Curl utils */
  rb_define_method(cCurlEasy, "escape", ruby_curl_easy_escape, 1);
  rb_define_method(cCurlEasy, "unescape", ruby_curl_easy_unescape, 1);

  /* Runtime support */
  rb_define_method(cCurlEasy, "clone", ruby_curl_easy_clone, 0);
  rb_define_alias(cCurlEasy, "dup", "clone");
  rb_define_method(cCurlEasy, "inspect", ruby_curl_easy_inspect, 0);

  rb_define_method(cCurlEasy, "multi", ruby_curl_easy_multi_get, 0);
  rb_define_method(cCurlEasy, "multi=", ruby_curl_easy_multi_set, 1);
  rb_define_private_method(cCurlEasy, "__curb_native_setup!", ruby_curl_easy_setup_self, 0);
  rb_define_private_method(cCurlEasy, "__curb_allow_proxy=", ruby_curl_easy_allow_proxy_set, 1);
  rb_define_private_method(cCurlEasy, "__curb_allow_unix_socket=", ruby_curl_easy_allow_unix_socket_set, 1);
  rb_define_private_method(cCurlEasy, "_take_callback_error", ruby_curl_easy_take_callback_error, 0);
  rb_define_method(cCurlEasy, "last_result", ruby_curl_easy_last_result, 0);
  rb_define_method(cCurlEasy, "last_error", ruby_curl_easy_last_error, 0);
  rb_define_method(cCurlEasy, "unsafe_destination_error", ruby_curl_easy_unsafe_destination_error_get, 0);
#ifdef HAVE_CURLOPT_UNIX_SOCKET_PATH
  rb_define_method(cCurlEasy, "unix_socket_path", ruby_curl_easy_unix_socket_path_get, 0);
#endif

  rb_define_method(cCurlEasy, "setopt", ruby_curl_easy_set_opt, 2);
  rb_define_method(cCurlEasy, "getinfo", ruby_curl_easy_get_opt, 1);
}
