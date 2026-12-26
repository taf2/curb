# ChangeLog
## 1.6.1
* Performance optimizations:
  * Accumulate default response bodies and headers in pre-sized native C buffers (`Content-Length` preallocation and excess-capacity trimming on unknown-length responses) with lazy Ruby `String` materialization on `body_str`/`header_str`, immediate release of the native buffer once materialized (preventing retained `Curl::Easy` handles from holding bodies twice), and `rb_gc_adjust_memory_usage` reporting so discarded handles with unread bodies trigger GC promptly.
  * Release the Ruby GVL during pure-C multi transfers by coalescing `curl_multi_perform` and `curl_multi_poll` into a single GVL-free drive loop (with `curl_multi_wakeup` unblocking for `Thread#raise`, `Thread#kill`, and signals), improving multi-threaded throughput (~2× on small GETs) while keeping small requests to a single GVL wait beside CPU-bound threads. Automatically keep the GVL held whenever any attached easy has Ruby I/O callbacks armed, including `put_data=` set after `Curl::Multi#add` and mid-transfer `body_str`/`header_str` reads.
  * Eliminate redundant safe-mode re-application, O(N²) allowlist deduplication, and repeated allowlist copying by caching applied safety state per `Curl::Easy` and `Curl::Multi` via monotonic generation/version counters, preserving compiled native host/CIDR rules across transfer cleanup, and using O(N) hash deduplication for large allowlists.
  * Eliminate quadratic `curl_slist` construction across HTTP headers, proxy headers, manual `Cookie` headers, FTP commands, `resolve`, `connect_to`, and list duplication using O(1) tail-pointer appends.
  * Add a lightweight `Curl::Multi.get` fast path for plain GET requests without `easy_options`, avoiding per-URL option hash allocation and callback lookups while preserving support for both `Array` and `#each`-only collections.
* Fork safety for `Curl::Multi` and `Curl::Easy`:
  * Track fork boundaries via `pthread_atfork()` / PID checks so inherited `CURLM*` handles are never passed to `curl_multi_cleanup()` in forked children — preventing deadlocks in libcurl 8.x's `Curl_thrdpool_destroy()` (notably on macOS and threaded-resolver builds) as well as preventing TLS `close_notify` on sockets shared with the parent.
  * Track per-multi opened sockets via `CURLOPT_OPENSOCKETFUNCTION` with `(st_dev, st_ino)` verification and close verified inherited TCP/TLS descriptors directly via `close()` when a forked child closes, collects, or reinitializes an inherited multi, so prefork workers do not retain parent connection descriptors (including under lowered `RLIMIT_NOFILE`).
  * Reclone pre-attached easy handles via `curl_easy_duphandle()` when a forked child performs, removes, closes, or resets them, preventing silently dropped transfers or `MultiAddedAlready` errors.
* CI & tests:
  * Add Ruby 4.1 to the CI matrix (Ubuntu and macOS), add a composite apt-install action for CI reliability, and add regression coverage in `tests/tc_curl_1_6_1_regressions.rb` and `tests/tc_curl_multi.rb`.

## 1.6.0
* Behavior changes:
  * `Curl::Easy#ssl_verify_host = true` now maps to `2` (instead of `1`, which libcurl >= 7.28.1 rejects); integer `1` is promoted to `2`, invalid values (such as `256` or `-1`) now raise `ArgumentError` instead of silently truncating to `0`, and `CURLOPT_SSL_VERIFYHOST` errors are checked (while tolerating non-SSL libcurl builds).
  * Empty allowlists (`allowed_hosts = []`, `allowed_cidrs = []`, and `allowed_proxy_hosts = []`) now fail closed and block destinations/proxies instead of being treated as unset (assign `nil` to unset an allowlist).
  * CR, LF, and NUL characters in `encoding` (`Accept-Encoding`), `CURLOPT_RANGE`, `ftp_commands`, `CURLOPT_FTP_ALTERNATIVE_TO_USER`, and `CURLOPT_FTP_ACCOUNT` now raise `ArgumentError`.
  * `Curl::Multi.http` now dispatches options with `public_send` (rejecting private setters), requires `max_connects` to be a positive integer, no longer mutates the caller's `urls_with_config` or `multi_options`, and creates a fresh `Curl::Easy` per queued request to prevent cookie/header/option leakage across requests while retaining `Curl::Multi` connection pooling.
  * `Curl::Multi#pipeline=` now returns the Ruby argument instead of raw C integers (`1`/`0`).
* Add full GC write-barrier protection (`RUBY_TYPED_WB_PROTECTED`) and movable compaction (`dcompact`) support to all four native TypedData classes (`Curl::Easy`, `Curl::Multi`, `Curl::PostField`, and `Curl::Upload`), using allocation-free `st_foreach_with_replace` for attached handles and cached socket IOs while keeping borrowed POST buffers pinned on libcurl builds without `CURLOPT_COPYPOSTFIELDS`.
* Harden native GC teardown, libcurl callbacks, cloning, and `Curl::Multi` lifecycle:
  * Track multi attachment via a pure C pointer so `RUBY_TYPED_FREE_IMMEDIATELY` `dfree` callbacks never dereference Ruby `VALUE`s during lazy sweep, and guarantee attachment table cleanup even if `curl_multi_remove_handle` returns an error.
  * Wrap all libcurl-invoked Ruby callbacks (default body/header buffers, read/seek, body/header procs, progress/xferinfo, debug) in `rb_protect` with `T_IMEMO`-safe `rb_errinfo()` handling so non-`StandardError` exceptions and non-local jumps (`throw`/`break`/`return`) cannot unwind across libcurl frames or corrupt deferred-exception state.
  * Use plain C `malloc`/`free` inside `CURLOPT_PREREQFUNCTION` so libcurl's prereq callback never invokes Ruby's allocator or GC.
  * Wrap `Curl::Easy#clone` before duplicating native resources, detach borrowed pointers upfront, rebind duplicated `curl_slist`s and callback userdata (keeping read/seek callbacks paired with their userdata), and preserve subclasses.
  * Block re-entrant `multi=`, `add`, and `setup` during callbacks and setup; ignore unattached handles in `_remove`; clear attached handles, request tracking, safety signatures, and deferred exceptions on `Curl::Multi` re-initialization; and close `Curl::Multi` deterministically if option setup raises in `Curl::Multi.http`.
  * Store the Fiber-scheduler socket IO cache in a C `st_table` on `Curl::Multi` (eliminating Ruby API calls from libcurl's socket callback), construct `IO.for_fd` atomically with `autoclose: false`, and free `ready_fds` if `rb_io_descriptor` raises during `io_select` dispatch.
* Optimize C extension and Ruby hot paths to reduce per-request allocations:
  * Encode `Curl::PostField#to_s` directly with an RFC 3986 percent-encoder into a single pre-sized Ruby `String` instead of creating and destroying a `CURL` handle per call.
  * Pre-intern hot Symbols, method IDs, frozen header keys, and `CURLOPT_*` symbol lookups; cache `max_body_bytes` natively; and build header/cookie `curl_slist`s directly via `rb_hash_foreach`/array loops with a stack buffer.
  * Add fast paths for safe-mode host/protocol checks, `Curl.urlalize`, `Curl.postalize`, and `Curl::Multi#perform` safety signature tracking.
* Fix bugs and security edge cases:
  * Check return codes for `CURLOPT_PROTOCOLS*` and `CURLOPT_REDIR_PROTOCOLS*` so invalid protocol strings raise and cannot leave `protocols_set` enabled to bypass `:public` `file://` checks.
  * Fix `connect_timeout` being overwritten to `0` by `CURLOPT_CONNECTTIMEOUT_MS` when `connect_timeout_ms` is unset.
  * Fix `Curl::Easy#put_data=` rejecting all non-`Hash` headers (preventing type-confusion crashes), fix a `Qnil` truthiness check that truncated chunked uploads with a preset `Transfer-Encoding` header to 0 bytes, and reset `CURLOPT_INFILESIZE(_LARGE)` when unset.
  * Anchor `Curl::Easy#status` to line start (preventing header spoofing and quadratic regex backtracking) and support HTTP/2 status lines without a reason phrase.
  * Fix `Curl::Easy.download` and `Curl::Multi.download` so unknown keys in download option hashes no longer silently drop `:download_dir` (with opt-in `strict: true` to raise `ArgumentError` on unknown keys), while preserving integer-indexed and empty `download_paths` hashes.
  * Fix `CURLOPT_PROXYUSERNAME` and `CURLOPT_PROXYPASSWORD` constant definitions in `ext/curb.c` (previously mapped to `CURLOPT_PASSWORD`).
  * Defer `CURLOPT_CUSTOMREQUEST` until `rb_ensure` in `http_patch`/`http_put` so errors do not leak custom HTTP methods, and guard request restoration with `native_active`.
* CI & tests:
  * Fix cookielist header assertions on libcurl >= 8.24 (#490).
  * Add a multi-libcurl CI matrix (Ubuntu 22.04 7.x, Ubuntu 24.04 8.5.x, latest release/RC, and libcurl `master`) and extensive regression coverage for security hardening, GC write barriers, and compaction.

## 1.5.1

* Fix GC rooting during `Curl::Easy` allocation and cloning, preserve POST buffers on older libcurl builds, and harden allowlist parsing and native object cleanup. Oversized inputs to URL encoding and decoding now raise `RangeError`.

## 1.5.0
* Behavior changes (may affect code that does not use the safety features): redirects are now capped at 30 when `max_redirects` is unset, where curb previously passed unlimited (set `max_redirects = -1` to restore unlimited); CR, LF, and NUL in headers, proxy headers, `useragent`, `cookies`, custom request methods, and `CURLOPT_REQUEST_TARGET` now raise `ArgumentError` instead of being sent; `easy.cookies=` is no longer sent to other hosts after a cross-host redirect on libcurl 7.83+; and replacing `post_body`/`put_data` or calling `http_post`/`http_put`/`http_patch`/`http_delete`/`http(verb)` while a transfer is active now raises `RuntimeError`. Under `network_policy = :public` (including `Curl.safe!`), `file://` URLs without a protocol allowlist, non-IP-literal DoH URLs, and Unix sockets without `allow_unix_socket` are refused, and safe mode now defaults to a 60s timeout and 20 redirects. Details for each are below.
* Read `Curl::Multi.default_timeout` once per `Curl::Multi#perform` instead of on every wait-loop pass. The setting lives in Ractor-local storage, so each read cost two Ruby method calls, and the polling loop read it up to twice per pass (50 MB download: 132–166 `Ractor.current` calls per perform → 14, independent of transfer length). Applies to both the polling and Fiber-scheduler socket-action loops. Changing `default_timeout` from a callback or perform block now takes effect on the next `perform`.
* Fix a use-after-free when request state is replaced while a transfer is active: `post_body=`, `put_data=`, `autoreferer=`, `http_post`, `http_put`, `http_patch`, `http_delete`, and `http(verb)` called from a callback on the same handle, or on a sibling handle in the same performing `Curl::Multi`, freed the body buffer libcurl was still sending and could crash or send freed memory. These now raise `RuntimeError` like `setopt` does, and re-running native setup on an active handle is rejected the same way. Reconfiguring a handle from completion callbacks or once its transfer finishes is unchanged. Add regression coverage for own-handle and sibling-handle mutation.
* Test suite: fix intermittent "Could not connect" failures in the per-test WEBrick fixture (seen in the macOS Fiber scheduler tests). It reserved a free port, released it, and re-bound it without a bind address; if the IPv4 bind then lost a race for that ephemeral port, WEBrick silently kept only its IPv6 listener and `127.0.0.1` refused connections. The fixture now binds `127.0.0.1` explicitly and lets the kernel choose the port at bind time.
* Make `CURLOPT_STDERR` safer against programmer mistakes such as closing the IO too early: previously libcurl wrote verbose output through the IO's own `FILE*`, so closing the IO (including the block form of `File.open`, or closing it after `Curl::Multi#add`) and performing again wrote through freed memory and could corrupt the heap. curb now hands libcurl a stream it owns on a duplicate descriptor, so verbose output keeps reaching the file after the caller closes their IO. The descriptor is released on replacement, `reset`, `close`, and GC; clones get their own. Non-writable IOs now raise `IOError` instead of silently dropping output. Add regression coverage for early close, multi transfers, clones, and descriptor release.
* Fix a `network_policy = :public` bypass through non-IP sockets: a Unix socket path set with `setopt(CURLOPT_UNIX_SOCKET_PATH, ...)` after `Curl::Multi#add` was used without any destination check. The socket-open policy check now refuses every non-IP socket unless Unix sockets were explicitly allowed (`allow_unix_socket`), regardless of when the option was set. Add regression coverage for late Unix socket configuration.
* Require public IP-literal DoH endpoints under `network_policy = :public`: libcurl's DoH lookups do not go through the socket policy, so a DoH URL such as `https://localhost/dns-query` (or `127.1`, `[::1]`, a private address) reached local services even with `allow_doh` enabled, and the per-handle policy did not check DoH URLs at all. DoH hostnames are now rejected because they resolve outside the policy; use an address such as `https://1.1.1.1/dns-query`. The host is taken from libcurl's own URL parser, so numeric shorthand forms are normalized before the check. Add regression coverage for loopback, private, shorthand, IPv6, and hostname endpoints.
* Reject `file://` URLs under `network_policy = :public` when no protocol allowlist is configured, since reading a local file opens no socket for the policy to check. An explicit allowlist that includes `:file` is still honored, and `Curl.safe!`/`safe_*` keep raising `UnsupportedProtocolError` through their HTTP/HTTPS allowlist. Add regression coverage.
* Stop sending `easy.cookies=` to other hosts on redirect: cookies were passed as `CURLOPT_COOKIE`, which libcurl sends to every host a redirect reaches. They are now sent as a `Cookie` header, which libcurl 7.83+ drops on cross-host redirects. An explicit `Cookie` header still takes precedence, and clearing `cookies` now stops sending them on a reused handle. With the cookie engine enabled (`enable_cookies` or `cookielist`), `cookies=` is still passed as `CURLOPT_COOKIE` so libcurl merges both into one `Cookie` line, and is still forwarded on redirect; use the cookie engine's domain-scoped cookies there. Add regression coverage for cross-host and same-host redirects.
* Cap redirects by default: curb passed `-1` (unlimited) as `CURLOPT_MAXREDIRS` whenever `max_redirects` was unset, overriding libcurl's own limit. Unset now means at most 30 redirects (libcurl 8.3+'s default, applied on every libcurl version); `max_redirects = -1` still allows unlimited redirects. `Curl.safe!`, `safe_*` helpers, and `Easy#safe_http!` additionally default to a 60-second timeout and at most 20 redirects, configurable through `SafetyConfig#timeout`/`#max_redirects` and the `:timeout`/`:max_redirects` helper options, and applied only when a handle has not set its own (unlimited redirects are capped). Add regression coverage for redirect loops and safe-mode limits.
* Reject CR, LF, and NUL characters in request headers, proxy headers, `useragent`, `cookies`, custom request methods (including `http(verb)`), and `CURLOPT_REQUEST_TARGET`, raising `ArgumentError`. libcurl sends these values verbatim, so a value built from user input could inject extra headers or split the request. Add regression coverage.
* Stop reserving 32 KB/16 KB body and header buffers on every perform: that capacity stayed attached to each returned `body_str`/`header_str`, so a 2 KB response held 32 KB. The buffers now start small, grow as data arrives, and are trimmed to fit once the transfer completes (5,000 retained 2 KB bodies: 164 MB → 10.4 MB; 20,000 reused-handle GETs: 29 minor GCs → 2). Request time and large downloads are unchanged. Add regression coverage for retained capacity and large bodies.
* Cut fiber-scheduler overhead for `Curl::Easy#perform`: the scheduler driver yielded on every `Curl::Multi#perform` pass, about five yields per request, although the socket-action loop already waits through the scheduler on each pass. It now yields only on the fallback wait loop (Windows and builds without socket-action support), which blocks the thread. Under Async, a sequential request drops from ~42 µs/53 allocations to ~33 µs/41, and 100 concurrent fibers from ~30 µs to ~19 µs per request. Add regression coverage that sibling fibers keep running while a large body streams.

## 1.4.1
* Fix CI fixtures for Windows file-URL normalization and libcurl/libpsl localhost cookie loading. Keep parallel multipart Ractor coverage on Windows without triggering Ruby VM bug #21537 through explicit worker GC; retain multipart compaction coverage in the PostField tests. Include this changelog and the transfer-guard regression tests in the gem package.
* Make `Curl.safe!` default to `network_policy = :public`, including calls without a configuration block. Global safe mode, `safe_*` helpers, and `Easy#safe_http!` now default to a configurable 10 MiB response-body cap, enforced for buffered responses and body callbacks. Explicit helper limits cannot weaken a tighter global cap. Trusted private destinations require an explicit global policy opt-out; raw requests outside safe mode retain their existing defaults. Add regression coverage for default SSRF blocking, multi policy refresh, body limits, and explicit overrides.
* Complete idle easy-handle detachment during repeated `initialize`, `close`, and `reset`: clear native attachment counts and Ruby request bookkeeping so the handle can be re-added immediately. Check failed libcurl escape/unescape allocations before accessing their results, raising `Curl::Err::CurlError`, and free returned buffers even if Ruby string allocation raises.
* Guard active multi transfers across GVL-releasing waits: reject access to attached easy handles and native multi mutations from other threads, including close/reset/clone, option changes, and removal. Reject destructive easy lifecycle operations and `setopt` while a transfer is active, while preserving cloning from callbacks on the performing thread. Release ownership on exceptions and interruption, and preserve it when reusing an autoclosed multi. Add concurrency regression tests for polling and socket-action performs.
* Protect multipart form construction from reentrant `Curl::Easy` access during field callbacks and string coercion, and keep the native lifecycle guard active through form cleanup. Use private native snapshots for multipart payloads so later callbacks, threads, or GC compaction cannot invalidate earlier fields. Avoid per-field VM-global GC root registration and an extra libcurl form copy; release temporary metadata snapshots immediately after form construction. Add regression coverage for POST/PATCH/PUT, exception recovery, string mutation, and compaction.
* Fix compiler-dependent crashes in multipart `Curl::PostField` uploads by coercing direct and block-provided content to strings before reading their pointers and lengths. Preserve `TypeError` for values without valid `to_str` conversion. Add regression coverage for content and buffered file fields, optional content types, and embedded NUL bytes.
* Fix SSRF protection in `Curl.safe_*` and `Curl::Easy#safe_http!`: enforce `network_policy = :public` alongside HTTP/HTTPS protocol limits, blocking loopback, private, and link-local destinations by default. Apply existing proxy and destination-override controls, and prevent weaker global or per-handle network policies from disabling protection. Safe helpers now reject trusted local services too; use raw helpers with explicit protocol limits for those requests. Response-body limits use the safe-mode default and can be configured through `max_body_bytes`. Add regression coverage for safe helpers, policy reapplication, and multi transfers.
* Fix crashes and uninitialized-memory reads when native operations are called on `Curl::Easy.allocate` or subclasses whose initializer omits `super`: reject uninitialized handles with `Curl::Err::FailedInitError`, initialize connection-info outputs, and check libcurl errors. Repeated `initialize` now detaches and frees the previous handle and rejects reinitialization during callbacks or native operations. Add regression coverage for allocation, subclasses, getters, lifecycle operations, and repeated initialization.
* Fix a use-after-free when `Curl::Easy#clone` or `#dup` is called from a callback during a multipart request: detach the temporary form from the clone before the original request frees it, and reset the clone's callback state. Supply new `PostField` objects to send a multipart request with the clone. Add regression coverage for body, header, progress, debug, and completion callbacks.

## 1.4.0
* Fix crashes when a user-supplied value's `#to_s` returns a non-String (e.g. a Fixnum): `Curl::PostField#to_s` (name and content coercion), `Curl::Easy#http_auth_types=`, and `Curl::Easy#escape` now use `rb_obj_as_string` instead of trusting a raw `#to_s` result, and `Curl::Easy#unescape` coerces its argument before use. Previously these passed the unchecked result straight to raw C string macros (`RSTRING_PTR`/`RSTRING_LEN`), which could segfault instead of raising.
* Fix `Curl::Easy#http_auth_types = [:basic, :digest]` (the documented array form), which previously stringified the whole Array and set no auth types.
* `Curl::Easy#proxy_auth_types=` now accepts auth type symbols (`:basic`, `[:basic, :ntlm]`, etc.) like `http_auth_types=`, in addition to an Integer mask.
* Fix a curl handle leak in `Curl::PostField#to_s` when the content proc, `#to_s`, or UTF-8 conversion raised.
* Add guarded Ractor support on Ruby 3.0+ with thread-safe libcurl builds: isolate mutable configuration and cleanup queues per Ractor, freeze exported string constants, default Easy handles to `CURLOPT_NOSIGNAL`, and cover concurrent Easy requests with regression tests.
* `Curl::Multi#perform` now waits with `curl_multi_poll` (libcurl 7.68+) instead of `curl_multi_fdset`/`select`. Sockets numbered above `FD_SETSIZE` (1024), common in long-running servers, no longer fall back to fixed 100ms sleeps (20 sequential GETs: 4.0s → 12ms); `Thread#raise`, `Thread#kill` and signals interrupt the wait immediately through `curl_multi_wakeup`; and idle waits follow libcurl's timeout instead of a fixed 100ms sleep. Older libcurl keeps the previous wait loop.
* Under a Fiber scheduler, the socket-action loop now mirrors libcurl's sockets into one epoll (Linux) or kqueue (macOS/BSD) descriptor and waits on it with the scheduler's `io_wait` hook. This avoids the optional `io_select` hook, which Async implements by starting a thread per call (50 concurrent downloads with a CPU-busy Ruby thread: 637ms → 131ms), and fixes schedulers without `io_select` waiting up to `Curl::Multi.default_timeout` behind an idle socket. Platforms without epoll/kqueue keep the previous paths.
* Make completion processing in `Curl::Multi` O(1) per finished transfer instead of copying every attached handle (16,000 transfers: 6.5s → 2.6s).
* Scheduler-driven `Curl::Easy#perform` now queues completions instead of scanning every waiter on each drive-loop pass.
* Fix an invalid `timeval` in the fallback wait loop when `Curl::Multi.default_timeout` exceeds 1000, and drop a retry loop for `CURLM_CALL_MULTI_PERFORM`, which libcurl has not returned since 7.20.
* Test suite: fix cookie-list tests on libcurl 8.22+ with libpsl (#483), fix a WEBrick teardown race that could hang CI (notably the valgrind job), space fiber stacks apart in `rake test:valgrind` so valgrind tracks fiber switches instead of reporting false invalid reads, skip wall-clock bounds under valgrind, and add coverage for the new wait paths, poller cleanup, and completion/waiter bookkeeping.

## 1.3.7
* Pin `Curl::Easy` wrappers during GC compaction so libcurl completion dispatch cannot follow a stale Ruby object reference (#482).
* Fix FTP option configuration (#481): add `Curl::Easy#ftp_create_missing_dirs` and its setter, export the available `CURLFTP_CREATE_DIR_*` mode constants, and route detected scalar/string FTP options through `Curl::Easy#set`.
* Make `Curl::Multi#perform` and scheduler-driven `Curl::Easy#perform` nonblocking under Fiber schedulers while preserving cancellation and final-yield behavior, including schedulers without `io_select`.

## 1.3.6
* Removing long standing potential for mis-use with the Thread.current caching of easy handles (potentially a breaking change for some but more likely a fix)
* Add safe request mode for fetching untrusted HTTP(S) URLs: `Curl.safe!`, `Curl.safe_get`, and `Curl::Easy#safe_http!`.
* Add `CURLOPT_CONNECT_TO`, `Curl::Easy#connect_to`, `CURLOPT_DOH_URL`, `Curl::Easy#doh_url`, and DoH SSL verification options.
* Restore Ruby 2.6 CI coverage and fix `Curl::Easy#perform` on Ruby 2.6 by avoiding finalizer-backed `ObjectSpace::WeakMap` entries for idle `Curl::Easy` references, including frozen easy handles.
* Extend Ruby 4.0.x valgrind test handling to Ruby 4.0.5 by filtering Ruby VM Fiber/block-handler noise while preserving reports for errors originating in `curb_core`.
* Harden `Curl::Easy`/`Curl::Multi` cleanup against re-entrant close during coercion and stale multi attachments.

## 1.3.5
* Improve Ruby 4.0.4 valgrind test handling by filtering Ruby VM Fiber/block-handler noise while preserving reports for errors originating in `curb_core`.
* Fix `Curl::Multi` socket-action Fiber scheduler handling with libcurl 8.20.0 by honoring libcurl timer deadlines, matching Ruby IO wrapper modes to socket interest, and using scheduler `io_select` for multi-fd waits.
* Fix `Curl::Multi#perform` so work added during the final idle yield is processed before autoclose, avoiding dropped queued requests.

## 1.3.4
* Fix `Curl::Multi` socket-action dispatch so ready sockets are collected before calling back into libcurl, avoiding invalid access when socket interest changes during iteration.
* Keep the Fiber scheduler socket-action IO cache registered with Ruby GC during `_socket_perform` and clear it during cleanup, avoiding stale Ruby object references under valgrind.
* Make Fiber scheduler tests avoid hardcoded port `9993` so local listeners or concurrent valgrind runs do not break the release suite.

## 1.3.3
* Skip the NTLM-specific username/password assertion when libcurl was built without NTLM support so newer libcurl builds do not fail by falling back to Basic auth.
* Fix `Curl::Easy#put_data=` with non-String `to_s` payloads so upload length calculation does not read non-String objects as Ruby strings.
* Guard `Curl::Easy#clone` against `curl_easy_duphandle` allocation failure so clone raises `NoMemError` instead of dereferencing a NULL handle.
* Guard `Curl::Multi` lifecycle during active `perform` calls so closing a multi handle from callbacks or perform blocks raises instead of freeing an in-use libcurl multi handle.
* Reject adding an active `Curl::Easy` handle to a second `Curl::Multi` before setup mutates request state.
* Restore one-shot request state for `HEAD`, `PATCH`, and `PUT` requests after success or callback/error unwinds so later requests do not inherit stale method/body options.
* Validate `Curl::Easy#put_data=` before mutating libcurl upload options, preventing failed setup paths from leaving stale upload callbacks installed.
* Preserve `CURLOPT_RESOLVE` values set through `Easy#set` across repeated performs, and allow resolve/FTP command entries that convert to strings.
* Fix older build fallback paths for `curl_multi_wait` and no-GVL `select`.
* Fix the Fiber scheduler socket-action path so single-socket waits pass the actual ready events back to libcurl, avoiding incomplete HTTP responses on macOS CI.
* Make legacy bug tests avoid hardcoded port `9999` so local SSH tunnels or other listeners do not break the release suite.
* Add regression coverage for multi lifecycle guards, active easy reuse, request state cleanup, upload setup rollback, resolve persistence, string-convertible resolve/FTP command entries, and scheduler socket waits.

## 1.3.2
* Fix `Curl::PostField` GC marking so block-backed content fields remain valid across GC and compaction.
* Fix upload read/seek callbacks to preserve Ruby exceptions, avoid unsafe unwinds through libcurl, and reject reads larger than libcurl's supplied buffer.
* Fix multipart POST/PATCH/PUT cleanup so partially built native forms are freed when form construction raises.
* Restore `Curl::Easy#last_error` after `Easy#close` by reattaching the libcurl error buffer to the reinitialized handle.
* Fix `Curl::Easy#clone` with `put_data` so upload callbacks and upload state belong to the clone instead of the original handle.
* Add regression coverage for native callback, multipart cleanup, clone upload, close/error-buffer, and `PostField` GC safety.

## 1.3.1
* Fix Ruby 4.x compatibility in `Curl::Multi`

## 1.3.0
### Breaking Changes
* `Curl::Multi#close` now permanently closes the multi handle. Code that previously called `close` and then reused the same `Curl::Multi` instance must now allocate a new multi handle instead. `Curl::Multi.autoclose` continues to use the internal reusable cleanup path for implicit autoclose and fiber-scheduler reuse.
* Callback exceptions raised during `Multi#perform` and scheduler-driven `Easy#perform` are now deferred until in-flight sibling transfers finish draining, and queued replacement work is no longer started once a deferred callback exception is pending. Applications that relied on immediate aborts or that enqueue new work from completion callbacks after a sibling failure may observe different control flow.
* `post_body=` and raw `CURLOPT_POSTFIELDS` assignments now snapshot the assigned Ruby string instead of aliasing later mutations to the caller's buffer. In addition, `easy.setopt(Curl::CURLOPT_POSTFIELDS, nil)` now clears the request body without implicitly switching the request back to GET; callers that relied on the old method-reset behavior must now set the method explicitly.
* `close` and `reset` are now blocked while progress, debug, and upload-read callbacks are active, matching the existing restriction for body and header callbacks. Code that performed cleanup directly inside those callbacks must move that work outside the callback.

### Changes
* Improve Ruby 4.x and newer libcurl compatibility by addressing typed-data conversion and deprecation issues in the extension build.
* Fix `post_body`, `CURLOPT_POSTFIELDS`, multipart form reuse, and `resolve` cleanup so request buffers and per-request native state stay valid across setup, mutation, and reset.
* Tighten `Curl::Easy` and `Curl::Multi` lifecycle cleanup to reduce leaks and stale handle references, including explicit clearing of idle `easy.multi` back-references when a multi is closed.
* Rework deferred callback exception handling for `Easy` and `Multi` so callback failures are re-raised on the originating request after sibling work drains, queued replacement work does not start once a deferred exception is pending, and deferred implicit-multi cleanup stays thread-affine.
* Preserve the original callback exception for frozen `Curl::Easy` handles instead of raising `FrozenError`.
* Improve Fiber scheduler integration so scheduler-driven `Easy#perform` reuses the shared multi correctly, keeps yielding timers/perform blocks while deferred completions drain, and wakes the originating waiter when deferred callback errors surface.
* Add leak-trace tooling plus broader regression coverage for cleanup, callback, scheduler, GC.compact, and test-server stale-lock edge cases; CI now runs the valgrind suite on Linux Ruby 4.0.

## 1.2.2
* Add `Curl::Easy#http_version` getter/setter along with HTTP/2 TLS/prior-knowledge constants so clients can force a specific HTTP protocol.
* Fix rare `Multi#perform` segfault with GC.compact by recovering the Easy when `CURLINFO_PRIVATE` is stale and pruning unknown handles.
* Store `ruby_curl_easy*` in `CURLOPT_PRIVATE` and use it for all libcurl callbacks (write/header/progress/debug) so GC.compact can’t invalidate stored VALUE pointers.
* Pass `ruby_curl_easy` as libcurl userdata for default body/header handlers so GC.compact can’t invalidate stored VALUE pointers.
* Safer GC: detach `Easy` from `Multi` during free to avoid dangling references.
* add work around for libcurl 8.16.0 max redirects regression

## 1.2.1
* Clarify cookie behavior in README and RDoc:
  - Differentiate between manual `cookies` header and the libcurl cookie engine
  - Add `cookielist=` helper and examples for manipulating engine cookies (ALL/SESS/FLUSH/RELOAD)
  - Note that `cookies = ''` clears the manual Cookie header; `nil` has no effect
* Add support for `CURLOPT_REQUEST_TARGET` (libcurl ≥ 7.55), including `easy.request_target=` setter, tests, and README usage notes
* Clarify that instance `easy.http_post` does not accept a URL argument; use `Curl::Easy.http_post(url, ...)` or set `easy.url` first
* Use after free fix

## 1.2.0
* Fix on_redirect callback being triggered when follow_location=false and max_redirects=0
* Add support for CURLOPT_NOPROXY option (#441)
* Fix Curl.spnego? to check for both CURL_VERSION_SPNEGO and CURL_VERSION_GSSNEGOTIATE (#227)
* Add Fiber scheduler awareness for Curl::Multi: prefer scheduler-friendly socket-action path and `rb_thread_fd_select` when available (non-Windows)
  - Add compile-time CURB_SOCKET_DEBUG flag to enable optional socket-action debug logging in curb_multi.c (default off; set CURB_SOCKET_DEBUG=1 when running extconf)
* When using request method HEAD ensure CURLOPT_NOBODY is set to 1 automatically
* Compiler checks run in parallel when building the extension JOBS=n to adjust concurrency of configure checks and build concurrency
* CI tests now run on Windows and MacOS

## 1.1.0
* Add support for CURLOPT_RESOLVE
  ```ruby
    require 'resolv'
    uri = URI.parse("https://google.com/")
    resolved_ip = Resolv.getaddress(uri.host)   # perform DNS lookup once
    mapping = "#{uri.host}:#{uri.port}:#{resolved_ip}"

    http = Curl::Easy.new("https://google.com/")
    http.setopt(Curl::CURLOPT_RESOLVE, [mapping])

    http.get

    assert_match(/GET/, http.body)
  ```
* allow configuration curl multi MAX_HOST_CONNECTIONS (#460)

    https://curl.se/libcurl/c/CURLMOPT_MAX_HOST_CONNECTIONS.html
## 1.0.9
* Fix for proxy headers see #457
* Add CI for Ruby 2.7, Ruby 3.3 and 3.4
## 1.0.8
* PUT and PATCH requests now behave like POST requests with multipart form data supporting http_post, http_put, and http_patch with PostField arguments
## 1.0.7
* Clean up easy handle after failing to add to a multi handle
* With newer versions of libcurl we can use curl_easy_escape instead of curl_escape, this should improve character encoding support
* When available use curl_multi_wait for greater system compatibility, users of libcurl 7.28.0 and later should benefit from this change
* Improve easy handle cloning to deep copy related lists, headers, cookies , proxy_headers, ftp_commands and resolve list.

* FTP: Document correct way to perform NLST/LIST (don’t use `ftp_commands` for data-transfer commands). Add README section for HTTP proxy tunnel usage and examples, including full LIST snippets. Map the following libcurl options through `Easy#set`:
  - `:dirlistonly` -> `CURLOPT_DIRLISTONLY`
  - `:ftp_use_epsv` -> `CURLOPT_FTP_USE_EPSV`
  - `:ftp_use_eprt` -> `CURLOPT_FTP_USE_EPRT`
  - `:ftp_skip_pasv_ip` -> `CURLOPT_FTP_SKIP_PASV_IP`
  Also expand `ftp_commands` RDoc with guidance to avoid LIST/NLST/PASV/EPSV there.
  Add a basic regression test in `tests/tc_ftp_options.rb` ensuring these options can be set without raising.
* Updating test suite and internal tools for ruby 3.4 
* CURLOPT_COOKIELIST support see examples:
```ruby
easy.setopt(Curl::CURLOPT_COOKIELIST, "Set-Cookie: c1=v1; domain=localhost; expires=#{expires.httpdate};")
easy.setopt(Curl::CURLOPT_COOKIELIST, [ ['.localhost', 'TRUE', '/', 'FALSE', 0, 'session', '42'].join("\t"),
                                        ['.localhost', 'TRUE', '/', 'FALSE', 0, 'session2', '84'].join("\t"), '', ].join("\n") )
```
* Add :on_missing to callbacks supported by Curl::Multi.http

## 1.0.6
* Fix for PUT request length calculation
  - see: #451
* Fix a double quote issue when evaluating cert's path
  - see: #454

## 1.0.5
* Add shorter response_code alias -> code
  ```
    Curl.get("https://github.com/taf2/curb").code # -> 200
  ```
## 1.0.4
* Improve exception handling from callback functions to ensure correct error line number is reported
* Resolve many compiler warnings
## 1.0.3
* Adjust how we handle exceptions to handle more cases
## 1.0.2
* Address alloc function T_DATA see: https://bugs.ruby-lang.org/issues/18007
* Add CURLOPT_PROXY_SSL_VERIFYHOST support
* Fix for exception handling in non standard callback functions on_redirect, on_complete
* Fix missing response code when using Curl::Multi.http with a block
* Fix to ensure redirect handler is called even when follow location is true
## 1.0.1
* Fix nested Curl.get/post inside of a block
  ```ruby
    r1 = Curl.get("http://example.com/1") {|http|
      r2 = Curl.get("http://example.com/2") {|h|
      }
    }
    r1.body # previously was r2's body... this is now fixed
  ```
* Restore compatibility with older libcurl installs
* Correctly set empty headers e.g. http.headers['Accept'] = '' # to remove the header from the request
## 1.0.0
* Add Ruby 3.1 to tests
* Support curlopt_protocols and curlopt_redir_protocols.
* Improved error handling via last_error tracking
* Added support for CURLOPT_RANGE

## 0.9.11
* Fixes for haproxy protocol via CURLOPT_HAPROXYPROTOCOL
* Ensure dev environments don't use older versions of rake when working on curb (not a production dependency)
* Many readmen updates - more windows support documentation
* Support added for CURLOPT_STDERR
## 0.9.8
### Fixes
* Fix build with curl `7.62.0`
* Support building against Ruby `1.8` to help people migrate to the future and beyond
### Enhancements
* Improve `timeout=` to allow Floating point values which will automatically switch to `timeout_ms`
* Add `SOCKS5_HOSTNAME` support
* Added `Curl::Multi.autoclose` and `Curl::Multi#close` to improve connection handling. In past releases connection
clean up only ever happens when GC runs. Now in this release you can explicitly control connections via
`multi.close` or have it always close your connections with `Curl::Multi.autoclose=true`
### Breaking Changes
* Request handling reduces C (lines of code), and might resolve segfault when mixing curb with ruby timeout
* Timeout change for anyone who expected `0.9` to equal `0` or `infinity`

## 0.9.7
### Breaking Changes
### Fixes
* Guard use of `CURLOPT_RESOLVE` in `#if HAVE_CURLOPT_RESOLVE`
* Prevent `NoMethodError` when no HTTP Status
* [`Curl.urlalize` will miss raw url's query params](https://github.com/taf2/curb/issues/330)
* [Fix SSL versions constant names](https://github.com/taf2/curb/pull/333)
### Enhancements
* Add `Curl::Easy#resolve` method to implement static IP overrides, bypassing DNS
* [Add new curl features](https://github.com/taf2/curb/pull/331)
* [Allow extending `Curl::Easy` and having a different number of constructor arguments
than `Curl::Easy` allows](https://github.com/taf2/curb/pull/329)

## 0.9.4
### Fixes
* [Fix `multi.pipeline`: `HAVE_CURLMOPT_PIPELINING` was never defined](https://github.com/taf2/curb/issues/298)
* Eliminate warnings on Ruby `2.4.1`
* [Hang in `select()`](https://github.com/taf2/curb/issues/323)
* Revert 'Experimenting with adding multi handle cleanup after every request, normally would be cleaned up with GC
(problem addressed by fix hang in `select()`)
* Prevent errant callbacks once the handle is cleaned up
### Enhancements
* Add `PATCH` support?
* Add support for `CURLOPT_PATH_AS_IS`
* Add `.cookielist` method to `Curb::Easy`
* Improved Windows compatibility

## 0.9.3
### Fixes
* Correctly check for constants that may not be present in older versions of Curl
 
## 0.9.2
* **Breaking change** - Change base class for exceptions from `Exception` to `StandardError`
### Fixes
* [Segmentation fault (introduced with commit 50ab567)](https://github.com/taf2/curb/issues/240)
* Use 64-bit int for key in hash of active easy handles, to avoid clobbering on 32-bit systems
* [Fix `http_auth_types` for `:any` and `:anysafe`](https://github.com/taf2/curb/issues/291)
* [Use `LONG2NUM` and `NUM2LONG` to support all values of the `long` type](https://github.com/taf2/curb/issues/295)
* [Support empty reason phrases in the HTTP status line](https://github.com/taf2/curb/issues/292)
### Enhancements
* Implement setting of `CURLOPT_MAXCONNECTS`
* Implement setting of `CURLOPT_FORBID_REUSE`
* Ability to specify specific allowed TLS versions when connecting
* Add support for `HTTP/2.0` and multiplexing
* Experimenting with adding multi handle cleanup after every request, normally would be cleaned up with GC

## 0.9.1
### Fixes
* Fix regression in `timeout`/`timeout_ms` handling

## 0.9.0
### Fixes
* Remove `CURLAUTH_ANY` as the default for authentication setting, as too many services in the world don't
respond correctly with a `401` but instead `403` so the option rarely works as we'd hope
* Use the memory address as the key to correctly keep a hash of active easy handles alive in the multi handle -- should
resolve existing reports of memory leaks as well as crashes under some conditions

## 0.8.9
### Fixes
* Only append query string if it exists
* Setting any of `CURLOPT_HEADER`, `CURLOPT_NOPROGRESS`, `CURLOPT_NOSIGNAL`, `CURLOPT_HTTPGET` did not work
(introduced in commits `4358d04` and `14e9b53`)
* Compilation for curl versions before `7.40.0`
* [`Curl::Multi.http` call of the `on_complete` callback expects unsupplied
parameter](https://github.com/taf2/curb/issues/270)
### Enhancements
* Add `Curl::HTTP_2_0`, and `Curl.http2?`
* Support `CURLOPT_UNIX_SOCKET_PATH` in `Curl::Easy`
* Add `timeout_ms`/`connect_timeout_ms` options
* Add `on_redirect` callback handling to `.http`

## 0.8.8
### Fixes
* [`Curl::Easy.http_get` broken on macOS](https://github.com/taf2/curb/pull/242)
 
## 0.8.7
### Breaking Changes
### Fixes
* Restore support for older, `pre-7.17` versions of curl (fixes CentOS 5 compatibility)
* Improve Ruby `2.2.x` support (use `rb_thread_fd_select` instead of `rb_thread_select`)
### Enhancements
* Add SOCKS4A support
* Allow custom ssl cipher lists
* Add install instructions for Windows
* Make it possible easily reset the Thread current handle (`Curl.reset`)

## 0.8.6
### Breaking Changes
### Fixes
* Add support for the new error `CURLM_ADDED_ALREADY` introduced at curl `7.33.0`
* Add conditionals for new `URLM_ADDED_ALREADY` error
* `Curl#urlalize` - `CGI.escape` for param values
* Use correct HTTP verb for DELETE requests (was `delete`, and some servers are apparently case sensitive)
* Typo in `ext/curb_errors.c`: `BadBasswordError` -> `BadPasswordError`
* Status method now returns the last status in the response header
### Enhancements
* Support Ruby `2.2.0`
* Support `CURLOPT_TCP_NODELAY` in `Curl::Easy`
* Raise an exception if `curb` doesn't know how to handle a `CURLOPT`
* Expose license via gemspec
* Implement seek function for multi-pass authentication uploads

## 0.8.5
### Fixes
* Guard against a curl without GSSAPI delegation compiled in
* Added `extconf.rb` entry for `appconnect`
* Reset handle before each call when using "super simple API"
### Enhancements
* Added support for `app_connect_time` from `libcurl`
* Alias `body_str` to `body` and `header_str` to `head`

## 0.8.4
### Fixes
* [Setting `post_body` to `nil` does not reset data posted in `http(:GET)`](https://github.com/taf2/curb/issues/133)
* Various spurious/inconsequential warnings
* `Curl.head` uses `OPTIONS` method instead of `HEAD` method
### Enhancements
* Make "super simple API" more efficient by storing `Curl::Easy` instance in `Thread.current`
* GSSAPI: Add required flags for GSSAPI delegation support
* GSSAPI: Allow setting of the new delegation flag
* GSSAPI: Implement support for libcurl SPNEGO flags in curb

## 0.8.3
### Fixes
* [Exception raised when process is signaled](https://github.com/taf2/curb/issues/117)
* [Curb always appends a query to request uris](https://github.com/taf2/curb/issues/137)

## 0.8.2
### Fixes
* Clang compatibility
### Enhancements
* Allow string data with simpler interface e.g. `Curl.post('...', 'data')`
 
## 0.8.1
### Fixes
* [Error installing on Ubuntu](https://github.com/taf2/curb/issues/106)
* Protect callbacks from reset/close
* `Curl::Multi` not actually performing HTTP requests in cases when the `:max_connects >= number of requests`
* Build error when compiled with `-Werror=format-security`
* `postalize` parameter escaping
### Enhancements
* Support `CURLINFO_REDIRECT_URL`
* Support `CURLOPT_RESUME_FROM` in `Curl::Easy`
* Add `.status` to `Curl::Easy` instances
* Support `CURLOPT_FAILONERROR`
* Add even easier interface: `Curl.get` / `Curl.post` / e.t.c

## 0.8.0
* **Breaking change** - `on_failure` only fires for 5xx responses 
### Fixes
* Error in README section for HTTP POST file upload.
### Enhancements
* Add a default for `resolve_mode` to `CURL_IPRESOLVE_WHATEVER` e.g. `:auto`
* Add `on_redirect` and `on_missing` callbacks for 3xx/4xx responses
* Allow `http_post(array_of_fields)` when using multipart form posts

## 0.7.18
### Fixes
* Check for obsolete, since it appears to be gone from later versions of libcurl per issue #100
* Regression in PUT requests with NULL bytes (caused by `RSTRING_PTR` => `StringValueCStr` change)

## 0.7.17
### Fixes
* Restore compatibility with 0.7.16 (e.g. suport for building without `CURLOPT_SEEKDATA`, etc)
* Use `rb_thread_blocking_region` when available in place of `rb_thread_select` for ruby 1.9.x
* Copy-paste mistake which made it impossible to set `CURLOPT_SSL_VERIFYHOST` to `2`
* Copy-paste mistake that caused `CURLOPT_SSL_VERIFYPEER` to be overwritten by the value of `use_netrc` setting
### Enhancements
* Warn on exceptions in success/failure/complete callbacks
* Use `StringValueCStr` more instead of the less safe `RSTRING_PTR`
* Defaulting `CURLOPT_SSL_VERIFYHOST` to `2` to make it consistent with cURLs default value

## 0.7.16
* Add better support for timeouts - issue 48
* Improve stability, avoid bus errors when raising in callbacks
* Allow Content-Length header when sending a PUT request
* Better handling of cacert
* Support `CURLOPT_IPRESOLVE`
* Allow `PostField.file#to_s`
* Minor refactoring to how `PostField.file` handles strings
* Accept symbol and any object that `responds_to?(:to_s)` for `easy.http(:verb)`
* Free memory sooner after a request finishes instead of waiting for garbage collection
* Fix crash when sending nil for the `http_put` body
* Fix inspect for `Curl::Easy`, thanks Hongli Lai
* Fix unit test assertions for `Curl::Multi`, thanks Hongli Lai

## 0.7.7
* `Curl::Multi` perform is more robust process callbacks before exiting the loop - issue 24.
Thanks to igrigorik and ramsingla
* improve `Curl::Multi` idle callback robustness, trigger callbacks more often - issue 24.
Thanks to igrigorik and ramsingla

## 0.7.6
* fix bug in http_* when http_delete or http("verb") raises an exception
* add support for autoreferrer e.g. if follow_location=true it will pass that along

## 0.7.5
* minor fix for no signal instead of INT2FIX Check boolean value
 
## 0.7.4
* add support to set the http version e.g. `easy.version = Curl::HTTP_1_1`
* add support to disable libcurls internal use of signals.

## 0.7.3
* Support rubinius
* allow Multi.download to be called without a block
* add additional `Multi.download` examples

## 0.7.2
* Start tracking high level changes
* Add `Curl::Easy#close` - hard close an easy handle
* Add `Curl::Easy#reset` - reset all settings but keep connections alive
* Maintain persistent connections for single easy handles
