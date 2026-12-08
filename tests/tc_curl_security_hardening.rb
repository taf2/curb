require File.expand_path(File.join(File.dirname(__FILE__), 'helper'))

# Regression coverage for request-hardening fixes: non-IP sockets and DoH
# endpoints under network_policy = :public, file:// under :public, cookies=
# on cross-host redirects, redirect/timeout defaults, and CR/LF injection.
class TestCurbCurlSecurityHardening < Test::Unit::TestCase
  include TestServerMethods

  def setup
    server_setup
    @servers = []
  end

  def teardown
    @servers.each(&:close)
    Curl.__send__(:clear_safe!) if Curl.respond_to?(:clear_safe!, true)
    super
  end

  # Starts a server on 127.0.0.1 that answers each request with the result of
  # the block (given the request path) and records [path, request headers].
  def scripted_server(&respond)
    server = TCPServer.new('127.0.0.1', 0)
    @servers << server
    log = Queue.new
    Thread.new do
      loop do
        client = begin
          server.accept
        rescue IOError, Errno::EBADF
          break
        end
        begin
          request = +''
          request << client.readpartial(4096) until request.include?("\r\n\r\n")
          path = request[/\A\S+ (\S+)/, 1]
          log << [path, request.split("\r\n\r\n", 2).first.lines.drop(1).map(&:strip)]
          client.write(respond.call(path))
        rescue IOError, SystemCallError
          nil
        ensure
          client.close
        end
      end
    end
    [server.addr[1], log]
  end

  def ok_response(body = 'ok')
    "HTTP/1.1 200 OK\r\nContent-Length: #{body.bytesize}\r\nConnection: close\r\n\r\n#{body}"
  end

  def redirect_response(location)
    "HTTP/1.1 302 Found\r\nLocation: #{location}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
  end

  def drain(log)
    entries = []
    entries << log.pop until log.empty?
    entries
  end

  def require_public_network_policy!
    Curl::Easy.new.network_policy = :public
  rescue NotImplementedError
    omit('network_policy=:public requires CURLOPT_OPENSOCKETFUNCTION support')
  end

  # --- non-IP sockets under :public ----------------------------------------

  def test_unix_socket_set_after_multi_add_is_blocked_by_public_policy
    omit('CURLOPT_UNIX_SOCKET_PATH not supported by this libcurl') unless Curl.const_defined?(:CURLOPT_UNIX_SOCKET_PATH)
    omit('Unix domain sockets are not available on this platform') if WINDOWS || !defined?(UNIXServer)
    require_public_network_policy!

    dir = Dir.mktmpdir('curb-unix')
    path = File.join(dir, 's.sock')
    server = UNIXServer.new(path)
    accepted = Queue.new
    thread = Thread.new do
      socket = server.accept
      accepted << true
      socket.readpartial(4096) rescue nil
      socket.write(ok_response('bypass'))
      socket.close
    end

    easy = Curl::Easy.new('http://198.51.100.1/')
    easy.network_policy = :public
    multi = Curl::Multi.new
    multi.add(easy)
    easy.setopt(Curl::CURLOPT_UNIX_SOCKET_PATH, path)
    multi.perform

    assert_not_equal 'bypass', easy.body_str
    assert_match(/non-IP socket/, easy.unsafe_destination_error)
    assert accepted.empty?, 'the Unix socket server must not be contacted'
  ensure
    multi.close if multi
    thread.kill if thread
    server.close if server
    FileUtils.rm_rf(dir) if dir
  end

  # --- DoH endpoints under :public ------------------------------------------

  def test_public_policy_requires_public_ip_literal_doh_endpoints
    omit('CURLOPT_DOH_URL not supported by this libcurl') unless Curl.const_defined?(:CURLOPT_DOH_URL)
    require_public_network_policy!

    blocked = %w[
      https://localhost/dns-query https://dns.example/dns-query
      https://127.0.0.1/dns-query https://127.1/dns-query https://2130706433/dns-query
      https://[::1]/dns-query https://[::ffff:127.0.0.1]/dns-query https://10.0.0.1/dns-query
    ]
    blocked.each do |doh_url|
      easy = Curl::Easy.new('http://198.51.100.1/')
      easy.network_policy = :public
      easy.doh_url = doh_url
      assert_raise(Curl::Err::UnsafeDestinationError, doh_url) { easy.__send__(:__curb_native_setup!) }
    end

    %w[https://1.1.1.1/dns-query https://[2606:4700:4700::1111]/dns-query].each do |doh_url|
      easy = Curl::Easy.new('http://198.51.100.1/')
      easy.network_policy = :public
      easy.doh_url = doh_url
      assert_nothing_raised(doh_url) { easy.__send__(:__curb_native_setup!) }
    end
  end

  def test_safe_mode_allow_doh_still_rejects_local_doh_endpoint
    omit('CURLOPT_DOH_URL not supported by this libcurl') unless Curl.const_defined?(:CURLOPT_DOH_URL)
    require_public_network_policy!
    port, log = scripted_server { |_| ok_response }

    Curl.safe! { |config| config.allow_doh = true }
    easy = Curl::Easy.new('http://example.com/')
    easy.doh_url = "https://localhost:#{port}/dns-query"

    error = assert_raise(Curl::Err::UnsafeDestinationError) { easy.perform }
    assert_match(/DoH URL must use a public IP address/, error.message)
    assert_empty drain(log)
  end

  def test_public_policy_doh_check_does_not_apply_without_policy
    omit('CURLOPT_DOH_URL not supported by this libcurl') unless Curl.const_defined?(:CURLOPT_DOH_URL)
    easy = Curl::Easy.new('http://198.51.100.1/')
    easy.doh_url = 'https://localhost/dns-query'
    assert_nothing_raised { easy.__send__(:__curb_native_setup!) }
  end

  # --- file:// under :public ------------------------------------------------

  def test_public_policy_rejects_file_urls_without_protocol_allowlist
    require_public_network_policy!
    ['file:///etc/hosts', 'FILE:///etc/hosts', 'file:/etc/hosts', "file://#{File.expand_path(__FILE__)}"].each do |url|
      easy = Curl::Easy.new(url)
      easy.network_policy = :public
      error = assert_raise(Curl::Err::UnsafeDestinationError, url) { easy.perform }
      assert_match(/file:\/\/ URLs are not allowed/, error.message)
    end
  end

  def test_public_policy_respects_explicit_file_protocol_allowlist
    require_public_network_policy!
    easy = Curl::Easy.new("file://#{File.expand_path(__FILE__)}")
    easy.network_policy = :public
    easy.allowed_protocols = [:file]
    easy.perform
    assert_match(/Regression coverage for request-hardening/, easy.body_str)
  end

  def test_file_urls_still_work_without_public_policy
    easy = Curl::Easy.new($TEST_URL)
    easy.perform
    assert_match(/DO NOT REMOVE THIS COMMENT/, easy.body_str)
  end

  # --- cookies= on redirects ------------------------------------------------

  def test_cookies_are_not_forwarded_to_a_different_host_on_redirect
    other_port, other_log = scripted_server { |_| ok_response }
    port, log = scripted_server { |_| redirect_response("http://127.0.0.1:#{other_port}/landing") }

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/start")
    easy.follow_location = true
    easy.cookies = 'session=secret'
    easy.perform

    assert_equal 200, easy.response_code
    first = drain(log)
    second = drain(other_log)
    assert_include first.first.last, 'Cookie: session=secret'
    assert_equal 1, second.length
    assert_empty second.first.last.grep(/\Acookie:/i), 'cookies= must not reach a different host'
  end

  def test_cookies_are_kept_on_same_host_redirect
    port, log = scripted_server { |path| path == '/start' ? redirect_response('/landing') : ok_response }

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/start")
    easy.follow_location = true
    easy.cookies = 'session=secret'
    easy.perform

    requests = drain(log)
    assert_equal ['/start', '/landing'], requests.map(&:first)
    requests.each { |(_, headers)| assert_equal ['Cookie: session=secret'], headers.grep(/\Acookie:/i) }
  end

  def test_explicit_cookie_header_still_wins_over_cookies
    port, log = scripted_server { |_| ok_response }

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/")
    easy.headers['Cookie'] = 'explicit=1'
    easy.cookies = 'session=secret'
    easy.perform

    assert_equal ['Cookie: explicit=1'], drain(log).first.last.grep(/\Acookie:/i)
  end

  def test_cookies_cleared_after_being_set_are_not_sent
    port, log = scripted_server { |_| ok_response }

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/")
    easy.cookies = 'session=secret'
    easy.perform
    easy.cookies = nil
    easy.perform

    first, second = drain(log)
    assert_equal ['Cookie: session=secret'], first.last.grep(/\Acookie:/i)
    assert_empty second.last.grep(/\Acookie:/i)
  end

  def test_cookies_merge_with_cookie_engine_on_one_line
    port, log = scripted_server do |path|
      if path == '/start'
        "HTTP/1.1 302 Found\r\nLocation: /landing\r\nSet-Cookie: fromserver=1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
      else
        ok_response
      end
    end

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/start")
    easy.follow_location = true
    easy.enable_cookies = true
    easy.cookies = 'session=secret'
    easy.perform

    landing = drain(log).last.last.grep(/\Acookie:/i)
    assert_equal 1, landing.length, 'the cookie engine and cookies= must share one Cookie line'
    assert_match(/fromserver=1/, landing.first)
    assert_match(/session=secret/, landing.first)
  end

  # --- redirect and timeout defaults ----------------------------------------

  def test_unset_max_redirects_caps_redirect_loops_at_thirty
    port, log = scripted_server { |path| redirect_response("/r#{path[/\d+/].to_i + 1}") }

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/r0")
    easy.follow_location = true
    assert_nil easy.max_redirects
    assert_raise(Curl::Err::TooManyRedirectsError) { easy.perform }
    assert_equal 31, drain(log).length
  end

  def test_explicit_unlimited_and_explicit_max_redirects_are_honored
    port, log = scripted_server { |path| (n = path[/\d+/].to_i) < 40 ? redirect_response("/r#{n + 1}") : ok_response }

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/r0")
    easy.follow_location = true
    easy.max_redirects = -1
    easy.perform
    assert_equal 200, easy.response_code
    assert_equal 41, drain(log).length

    easy.max_redirects = 2
    assert_raise(Curl::Err::TooManyRedirectsError) { easy.perform }
    assert_equal 3, drain(log).length
  end

  def test_safe_mode_applies_default_timeout_and_redirect_cap
    config = Curl::SafetyConfig.new
    assert_equal 60, config.timeout
    assert_equal 20, config.max_redirects

    Curl.safe!
    easy = Curl::Easy.new('http://198.51.100.1/')
    Curl.__send__(:apply_safety!, easy)
    assert_equal 60.0, easy.timeout
    assert_equal 20, easy.max_redirects

    unlimited = Curl::Easy.new('http://198.51.100.1/')
    unlimited.max_redirects = -1
    Curl.__send__(:apply_safety!, unlimited)
    assert_equal 20, unlimited.max_redirects
  end

  def test_safe_mode_keeps_handle_limits_and_accepts_overrides
    Curl.safe!
    own = Curl::Easy.new('http://198.51.100.1/')
    own.timeout = 5
    own.max_redirects = 3
    Curl.__send__(:apply_safety!, own)
    assert_equal 5.0, own.timeout
    assert_equal 3, own.max_redirects
    Curl.__send__(:clear_safe!)

    helper = Curl::Easy.new('http://198.51.100.1/')
    helper.safe_http!(:timeout => 7, :max_redirects => 2)
    assert_equal 7.0, helper.timeout
    assert_equal 2, helper.max_redirects

    Curl.safe! { |c| c.timeout = nil; c.max_redirects = nil }
    disabled = Curl::Easy.new('http://198.51.100.1/')
    Curl.__send__(:apply_safety!, disabled)
    assert_equal 0.0, disabled.timeout
    assert_nil disabled.max_redirects
  end

  def test_safety_config_validates_limits
    config = Curl::SafetyConfig.new
    assert_raise(ArgumentError) { config.timeout = 0 }
    assert_raise(ArgumentError) { config.timeout = -1 }
    assert_raise(ArgumentError) { config.max_redirects = -1 }
    config.timeout = 1.5
    config.max_redirects = 0
    assert_equal 1.5, config.timeout
    assert_equal 0, config.max_redirects
  end

  # --- CR/LF/NUL injection --------------------------------------------------

  INJECTIONS = {
    'header value' => ->(easy) { easy.headers['X-User'] = "alice\r\nX-Injected: yes" },
    'header name' => ->(easy) { easy.headers["X-A\r\nX-Injected"] = 'yes' },
    'header array entry' => ->(easy) { easy.headers = ["X-User: alice\nX-Injected: yes"] },
    'header string' => ->(easy) { easy.headers = "X-User: alice\r\nX-Injected: yes" },
    'header NUL' => ->(easy) { easy.headers['X-User'] = "alice\0X-Injected: yes" },
    'useragent' => ->(easy) { easy.useragent = "ua\r\nX-Injected: yes" },
    'cookies' => ->(easy) { easy.cookies = "a=1\r\nX-Injected: yes" },
    'encoding' => ->(easy) { easy.encoding = "gzip\r\nX-Injected: yes" },
  }.freeze

  def test_crlf_in_request_headers_is_rejected
    port, log = scripted_server { |_| ok_response }
    INJECTIONS.each do |name, inject|
      easy = Curl::Easy.new("http://127.0.0.1:#{port}/")
      inject.call(easy)
      error = assert_raise(ArgumentError, name) { easy.perform }
      assert_match(/must not contain CR, LF, or NUL/, error.message, name)
    end
    assert_empty drain(log), 'no injected request may reach the server'
  end

  def test_crlf_in_proxy_headers_is_rejected
    omit('proxy_headers not supported') unless Curl::Easy.method_defined?(:proxy_headers=)
    easy = Curl::Easy.new('http://198.51.100.1/')
    easy.proxy_headers['X-Proxy'] = "a\r\nX-Injected: yes"
    assert_raise(ArgumentError) { easy.__send__(:__curb_native_setup!) }
  end

  def test_crlf_in_request_method_and_target_is_rejected
    easy = Curl::Easy.new(TestServlet.url)
    assert_raise(ArgumentError) { easy.setopt(Curl::CURLOPT_CUSTOMREQUEST, "GET / HTTP/1.1\r\nX-Injected: yes\r\n\r\nGET") }
    assert_raise(ArgumentError) { easy.http("GET\r\nX-Injected: yes") }
    if Curl.const_defined?(:CURLOPT_REQUEST_TARGET)
      assert_raise(ArgumentError) { easy.setopt(Curl::CURLOPT_REQUEST_TARGET, "/\r\nX-Injected: yes") }
    end
  end

  def test_ordinary_headers_and_header_removal_still_work
    port, log = scripted_server { |_| ok_response }
    easy = Curl::Easy.new("http://127.0.0.1:#{port}/")
    easy.headers['X-User'] = 'alice'
    easy.headers['Accept'] = ''
    easy.useragent = 'curb-test/1.0'
    easy.perform

    headers = drain(log).first.last
    assert_include headers, 'X-User: alice'
    assert_include headers, 'User-Agent: curb-test/1.0'
    assert_empty headers.grep(/\AAccept:/i)
  end

  def test_crlf_in_range_and_ftp_commands_is_rejected
    easy = Curl::Easy.new('http://198.51.100.1/')
    assert_raise(ArgumentError) { easy.setopt(Curl::CURLOPT_RANGE, "0-10\r\nX-Injected: yes") }

    easy.ftp_commands = ["NOOP\r\nDELE secret"]
    assert_raise(ArgumentError) { easy.__send__(:__curb_native_setup!) }
  end

  # --- ssl_verify_host hardening -------------------------------------------

  def test_ssl_verify_host_true_uses_value_two_and_rejects_truncating_integers
    easy = Curl::Easy.new('https://198.51.100.1/')
    easy.ssl_verify_host = false
    assert_equal false, easy.ssl_verify_host?

    easy.ssl_verify_host = true
    assert_equal 2, easy.ssl_verify_host
    assert_equal true, easy.ssl_verify_host?

    easy.ssl_verify_host = 1
    assert_equal 2, easy.ssl_verify_host
    assert_equal true, easy.ssl_verify_host?

    assert_raise(ArgumentError) { easy.ssl_verify_host = 256 }
    assert_raise(ArgumentError) { easy.ssl_verify_host = -1 }
    assert_equal 2, easy.ssl_verify_host

    # Setup must succeed when re-enabling verification after false.
    easy.__send__(:__curb_native_setup!)
  end

  # --- CURLOPT_PROTOCOLS_STR error check -----------------------------------

  def test_invalid_protocols_str_raises_and_does_not_bypass_public_file_block
    omit('CURLOPT_PROTOCOLS_STR not supported by this libcurl') unless Curl.const_defined?(:CURLOPT_PROTOCOLS_STR)
    require_public_network_policy!

    easy = Curl::Easy.new($TEST_URL)
    easy.network_policy = :public

    assert_raise(Curl::Err::UnsupportedProtocolError, Curl::Err::BadFunctionArgumentError) do
      easy.setopt(Curl::CURLOPT_PROTOCOLS_STR, 'bogus_invalid_proto')
    end

    assert_raise(Curl::Err::UnsafeDestinationError) do
      easy.perform
    end
  end

  # --- empty allowlists fail closed ----------------------------------------

  def test_empty_allowed_hosts_blocks_connections
    port, log = scripted_server { |_| ok_response }
    easy = Curl::Easy.new("http://127.0.0.1:#{port}/")
    easy.allowed_hosts = []

    assert_equal [], easy.allowed_hosts
    assert_raise(Curl::Err::UnsafeDestinationError) { easy.perform }
    assert_empty drain(log)
  end

  def test_empty_allowed_cidrs_blocks_public_connections
    require_public_network_policy!
    easy = Curl::Easy.new('http://1.1.1.1/')
    easy.network_policy = :public
    easy.allowed_cidrs = []
    easy.connect_timeout_ms = 50

    assert_equal [], easy.allowed_cidrs
    assert_raise(Curl::Err::UnsafeDestinationError) { easy.perform }
    assert_match(/outside allowed CIDR ranges/, easy.unsafe_destination_error)
  end

  def test_safe_bang_preserves_empty_host_allowlist
    port, log = scripted_server { |_| ok_response }
    Curl.safe! do |config|
      config.network_policy = :none
      config.allowed_hosts = []
    end
    assert_raise(Curl::Err::UnsafeDestinationError) do
      Curl.get("http://127.0.0.1:#{port}/") { |easy| easy.follow_location = true }
    end
    assert_empty drain(log)
  end

  def test_safe_bang_passes_empty_cidr_allowlist_to_native_handle
    require_public_network_policy!
    Curl.safe! { |config| config.allowed_cidrs = [] }
    multi = Curl::Multi.new
    easy = Curl::Easy.new('http://1.1.1.1/')
    multi.add(easy)
    assert_equal [], easy.allowed_cidrs
    multi.perform
    assert_match(/outside allowed CIDR ranges/, easy.unsafe_destination_error)
  ensure
    multi.close if multi
  end

  # --- put_data= type safety and chunked IO handling -----------------------

  def test_put_data_rejects_non_hash_headers_without_crashing
    require 'stringio'
    easy = Curl::Easy.new('http://127.0.0.1:1/')
    easy.headers = 123

    assert_raise(RuntimeError) { easy.put_data = 'payload' }

    str_easy = Curl::Easy.new('http://127.0.0.1:1/')
    str_easy.put_data = 'payload'
    assert_equal '', str_easy.headers['Expect']
    assert_false str_easy.headers['Expect'].frozen?

    io_easy = Curl::Easy.new('http://127.0.0.1:1/')
    io_easy.put_data = StringIO.new('payload')
    assert_equal 'chunked', io_easy.headers['Transfer-Encoding']
    assert_false io_easy.headers['Transfer-Encoding'].frozen?
  end

  def test_put_data_with_preset_transfer_encoding_sends_full_body
    require 'stringio'
    received = Queue.new
    server = TCPServer.new('127.0.0.1', 0)
    @servers << server
    Thread.new do
      client = server.accept
      begin
        data = +''
        data << client.readpartial(4096) until data.include?("\r\n\r\n")
        if data =~ /transfer-encoding:\s*chunked/i
          data << client.readpartial(4096) until data.include?("0\r\n\r\n")
        end
        received << data
        client.write(ok_response('stored'))
      rescue IOError, SystemCallError
        nil
      ensure
        client.close
      end
    end

    easy = Curl::Easy.new("http://127.0.0.1:#{server.addr[1]}/upload")
    easy.headers['Transfer-Encoding'] = 'chunked'
    easy.put_data = StringIO.new('chunked-body-payload')
    easy.perform

    assert_equal 200, easy.response_code
    raw_request = received.pop
    assert_match(/chunked-body-payload/, raw_request)
  end

  # --- Curl::Easy#status header spoofing and HTTP/2 ------------------------

  def test_status_ignores_spoofed_status_lines_inside_headers_and_handles_http2
    spoofed = Curl::Easy.new
    spoofed.define_singleton_method(:header_str) do
      "HTTP/1.1 403 Forbidden\r\nX-Note: HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"
    end
    assert_equal '403 Forbidden', spoofed.status

    http2 = Curl::Easy.new
    http2.define_singleton_method(:header_str) do
      "HTTP/2 200\r\ncontent-length: 0\r\n\r\n"
    end
    assert_equal '200', http2.status
  end

  # --- Curl::Multi.http handle isolation, public_send, and validation ------

  def test_multi_http_isolates_headers_and_rejects_private_setters
    port, log = scripted_server { |_| ok_response }
    urls = [
      { :url => "http://127.0.0.1:#{port}/second", :method => :get },
      { :url => "http://127.0.0.1:#{port}/first", :method => :get, :headers => { 'Authorization' => 'Bearer secret' } }
    ]
    original_urls = urls.dup
    multi_opts = { :max_connects => 1 }

    Curl::Multi.http(urls, multi_opts) { |_easy, code, _method| assert_equal 200, code }

    assert_equal original_urls, urls, 'Curl::Multi.http should not mutate caller urls array'
    entries = drain(log)
    assert_equal 2, entries.length
    first_req = entries.find { |path, _| path == '/first' }
    second_req = entries.find { |path, _| path == '/second' }
    assert_include first_req.last, 'Authorization: Bearer secret'
    assert_empty second_req.last.grep(/\Aauthorization:/i), 'Authorization header must not leak to reused handle'

    assert_raise(NoMethodError) do
      Curl::Multi.http([{ :url => "http://127.0.0.1:#{port}/", :__curb_allow_proxy => true }])
    end

    assert_raise(ArgumentError) do
      Curl::Multi.http([{ :url => "http://127.0.0.1:#{port}/" }], { :max_connects => 0 })
    end
    assert_raise(ArgumentError) do
      Curl::Multi.http([{ :url => "http://127.0.0.1:#{port}/" }], { :max_connects => -1 })
    end

    assert_equal true, Curl::Multi.http([])

    created_multi = nil
    orig_new = Curl::Multi.method(:new)
    Curl::Multi.singleton_class.define_method(:new) do |*a, &b|
      created_multi = orig_new.call(*a, &b)
    end
    begin
      assert_raise(NoMethodError) do
        Curl::Multi.http([{ :url => "http://127.0.0.1:#{port}/" }], { :nonexistent_multi_opt => 1 })
      end
      assert_not_nil created_multi
      assert_raise(Curl::Err::MultiBadHandle) { created_multi.__send__(:_remove, Curl::Easy.new) }
    ensure
      Curl::Multi.singleton_class.remove_method(:new)
    end
  end

  def test_multi_http_keeps_learned_cookies_with_the_originating_request
    port, log = scripted_server do |path|
      if path == '/start'
        "HTTP/1.1 302 Found\r\nLocation: /landing\r\nSet-Cookie: session=first; Path=/\r\nContent-Length: 0\r\n\r\n"
      else
        ok_response
      end
    end
    base = "http://127.0.0.1:#{port}"
    requests = [
      { url: "#{base}/next", enable_cookies: true },
      { url: "#{base}/start", enable_cookies: true, follow_location: true }
    ]
    Curl::Multi.http(requests, max_connects: 1)
    entries = drain(log)
    assert_equal %w[/start /landing /next], entries.map(&:first)
    assert_include entries[1].last, 'Cookie: session=first'
    assert_empty entries[2].last.grep(/\ACookie:/i)
  end

  def test_followed_redirect_dispatches_final_error_when_no_redirect_handler
    port, _log = scripted_server do |path|
      if path.start_with?('/start/')
        redirect_response("/#{path.split('/').last}")
      else
        "HTTP/1.1 #{path[1..-1]} Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
      end
    end
    callbacks = []
    [404, 500].each do |status|
      easy = Curl::Easy.new("http://127.0.0.1:#{port}/start/#{status}")
      easy.follow_location = true
      easy.on_missing { |c, _| callbacks << [:missing, c.response_code] }
      easy.on_failure { |c, _| callbacks << [:failure, c.response_code] }
      easy.perform
    end
    assert_equal [[:missing, 404], [:failure, 500]], callbacks
  end

  # --- download unknown options must not silently drop :download_dir -------

  def test_download_honors_download_dir_with_unknown_option_keys_and_supports_strict
    port, _log = scripted_server { |_| ok_response('data') }
    url = "http://127.0.0.1:#{port}/target.txt"

    Dir.mktmpdir('curb-dl-cwd-') do |cwd|
      Dir.mktmpdir('curb-dl-safe-') do |safe_dir|
        Dir.chdir(cwd) do
          # Default lax mode ignores unknown keys while still honoring :download_dir.
          Curl::Multi.download([url], {}, {}, { :download_dir => safe_dir, :unknown_opt => true })
          assert_empty Dir.children(cwd), 'must not silently fall back to writing in CWD'
          assert_equal 'data', File.read(File.join(safe_dir, 'target.txt'))

          File.unlink(File.join(safe_dir, 'target.txt'))

          Curl::Easy.download(url, { :download_dir => safe_dir, :unknown_opt => true })
          assert_empty Dir.children(cwd), 'must not treat options hash as a filename'
          assert_equal 'data', File.read(File.join(safe_dir, 'target.txt'))

          File.unlink(File.join(safe_dir, 'target.txt'))

          # Opt-in strict mode rejects unknown option keys.
          assert_raise(ArgumentError) do
            Curl::Multi.download([url], {}, {}, { :download_dir => safe_dir, :unknown_opt => true, :strict => true })
          end
          assert_empty Dir.children(cwd)
          assert_empty Dir.children(safe_dir)

          assert_raise(ArgumentError) do
            Curl::Easy.download(url, { :download_dir => safe_dir, :unknown_opt => true, :strict => true })
          end
          assert_empty Dir.children(cwd)
          assert_empty Dir.children(safe_dir)
        end
      end
    end
  end

  def test_multi_download_accepts_empty_index_map_with_options
    port, _log = scripted_server { |_| ok_response('downloaded') }
    Dir.mktmpdir do |dir|
      Curl::Multi.download(["http://127.0.0.1:#{port}/derived.txt"], {}, {}, {}, { download_dir: dir })
      assert_equal 'downloaded', File.read(File.join(dir, 'derived.txt'))
    end
  end

  # --- Curl::Multi#pipeline= return value & proxy auth constants -----------

  def test_multi_pipeline_setter_returns_ruby_value
    multi = Curl::Multi.new
    assert_equal true, multi.__send__(:pipeline=, true)
    assert_equal false, multi.__send__(:pipeline=, false)
  ensure
    multi.close if multi
  end

  def test_proxy_username_and_password_constants_are_distinct
    if Curl.const_defined?(:CURLOPT_PROXYUSERNAME)
      assert_not_equal Curl::CURLOPT_PASSWORD, Curl::CURLOPT_PROXYUSERNAME
    end
    if Curl.const_defined?(:CURLOPT_PROXYPASSWORD)
      assert_not_equal Curl::CURLOPT_PASSWORD, Curl::CURLOPT_PROXYPASSWORD
    end
  end

  # --- Batch 2: native GC, UAF, rb_protect, and reentrancy hardening -------

  def test_non_standard_error_and_throw_in_body_callback_do_not_corrupt_multi
    port, _log = scripted_server { |_| ok_response('hello world') }
    custom_exception = Class.new(Exception)

    multi = Curl::Multi.new
    easy1 = Curl::Easy.new("http://127.0.0.1:#{port}/exc")
    easy1.on_body { raise custom_exception, 'non-standard error' }
    multi.add(easy1)

    err = assert_raise(custom_exception) { multi.perform }
    assert_equal 'non-standard error', err.message

    # If longjmp unwound across libcurl, multi would be stuck with
    # CURLM_RECURSIVE_API_CALL; verify multi still works cleanly.
    easy2 = Curl::Easy.new("http://127.0.0.1:#{port}/after")
    multi.add(easy2)
    multi.perform
    assert_equal 200, easy2.response_code
    assert_equal 'hello world', easy2.body_str

    # Non-local throw (with an enclosing catch) inside on_body must abort cleanly
    # without longjmping across libcurl frames or crashing on T_IMEMO errinfo.
    easy3 = Curl::Easy.new("http://127.0.0.1:#{port}/throw")
    easy3.on_body { throw :escape_body }
    multi.add(easy3)
    caught = catch(:escape_body) do
      assert_raise(Curl::Err::AbortedByCallbackError) { multi.perform }
      :aborted_cleanly
    end
    assert_equal :aborted_cleanly, caught

    easy4 = Curl::Easy.new("http://127.0.0.1:#{port}/after_throw")
    multi.add(easy4)
    multi.perform
    assert_equal 200, easy4.response_code
  ensure
    multi.close if multi
  end

  def test_frozen_body_str_in_default_body_handler_is_protected
    port, _log = scripted_server { |_| ok_response('payload') }
    easy = Curl::Easy.new("http://127.0.0.1:#{port}/frozen")
    easy.on_header do |hdr|
      easy.body_str.freeze if easy.body_str
      hdr.bytesize
    end

    assert_raise(FrozenError) { easy.perform }

    # Handle must still be clean and reusable after the protected error.
    easy.on_header
    easy.perform
    assert_equal 200, easy.response_code
    assert_equal 'payload', easy.body_str
  end

  def test_throw_in_on_complete_propagates_cleanly_without_imemo_leak
    port, _log = scripted_server { |_| ok_response('done') }
    multi = Curl::Multi.new
    easy = Curl::Easy.new("http://127.0.0.1:#{port}/complete")
    easy.on_complete { throw :stop_multi, :stopped }
    multi.add(easy)

    result = catch(:stop_multi) do
      multi.perform
      :not_thrown
    end

    assert_equal :stopped, result
    assert !multi.instance_variable_defined?(:@__curb_deferred_exception)
  ensure
    multi.close if multi
  end

  def test_clone_rebinds_slists_and_survives_closing_original
    port, log = scripted_server { |_| ok_response('cloned-ok') }
    original = Curl::Easy.new("http://127.0.0.1:#{port}/clone")
    original.headers['X-Clone-Test'] = 'yes'
    original.perform
    assert_equal 200, original.response_code

    cloned = original.clone
    original.close
    original = nil
    GC.start

    cloned.perform
    assert_equal 200, cloned.response_code
    assert_equal 'cloned-ok', cloned.body_str
    entries = drain(log)
    assert_equal 2, entries.length
    assert_include entries.last.last, 'X-Clone-Test: yes'
  ensure
    cloned.close if cloned
  end

  def test_close_inside_overridden_perform_is_blocked_during_request_restore
    easy = Curl::Easy.new('http://127.0.0.1:1/')
    easy.define_singleton_method(:perform) do
      close
    end

    err = assert_raise(RuntimeError) { easy.http('GET') }
    assert_match(/active/i, err.message)
  end

  def test_reentrant_multi_set_in_callback_and_add_in_setup_are_blocked
    port, _log = scripted_server { |_| ok_response('ok') }

    multi = Curl::Multi.new
    easy = Curl::Easy.new("http://127.0.0.1:#{port}/cb")
    callback_err = nil
    easy.on_body do |chunk|
      begin
        easy.__send__(:_curb_native_multi_set, nil)
      rescue RuntimeError => e
        callback_err = e
      end
      chunk.bytesize
    end
    multi.add(easy)
    multi.perform
    assert_kind_of RuntimeError, callback_err

    # Re-entrant multi.add during ruby_curl_easy_setup (via header#to_s)
    easy2 = Curl::Easy.new("http://127.0.0.1:#{port}/reenter")
    reentrant_header = Object.new
    reentrant_header.define_singleton_method(:to_s) do
      multi.add(easy2)
      'X-Reenter: 1'
    end
    easy2.headers = [reentrant_header]
    assert_raise(RuntimeError) { multi.add(easy2) }
  ensure
    multi.close if multi
  end

  def test_multi_native_remove_ignores_unattached_easy_and_reinit_detaches_cleanly
    port, _log = scripted_server { |_| ok_response('ok') }
    multi1 = Curl::Multi.new
    multi2 = Curl::Multi.new
    easy1 = Curl::Easy.new("http://127.0.0.1:#{port}/1")
    easy2 = Curl::Easy.new("http://127.0.0.1:#{port}/2")

    easy1.allowed_hosts = ['127.0.0.1']
    multi1.add(easy1)
    multi2.add(easy2)
    multi1.__send__(:_remove, easy2)

    assert_equal multi2, easy2.multi
    assert_equal 1, multi1.requests.size

    # Re-initializing multi1 must detach easy1 cleanly without leaking or crashing,
    # and clear any stashed deferred exception state.
    multi1.instance_variable_set(:@__curb_deferred_exception, RuntimeError.new('stale'))
    multi1.instance_variable_set(:@__curb_deferred_exception_source_id, easy1.object_id)
    multi1.__send__(:initialize)
    assert_nil easy1.multi
    assert_predicate multi1, :idle?
    assert_empty multi1.__send__(:__curb_native_safety_signatures)
    assert_false multi1.instance_variable_defined?(:@__curb_deferred_exception)
    assert_false multi1.instance_variable_defined?(:@__curb_deferred_exception_source_id)
    multi1.add(easy1)
    multi1.perform
    assert_equal 200, easy1.response_code
    multi2.perform
    assert_equal 200, easy2.response_code
  ensure
    multi1.close if multi1
    multi2.close if multi2
  end

  def test_failed_http_patch_does_not_leak_customrequest_method
    easy = Curl::Easy.new(TestServlet.url)
    bad_arg = Object.new
    bad_arg.define_singleton_method(:to_s) { raise 'boom' }

    assert_raise(RuntimeError) { easy.http_patch(bad_arg) }

    easy.perform
    assert_equal 200, easy.response_code
    assert_match(/\AGET\b/, easy.body_str)
  end

  def test_typed_data_objects_are_wb_protected
    require 'objspace'
    omit('ObjectSpace.dump unavailable') unless ObjectSpace.respond_to?(:dump)

    [
      Curl::Easy.new('http://127.0.0.1:1/'),
      Curl::Multi.new,
      Curl::PostField.content('field', 'value'),
      Curl::Upload.new
    ].each do |obj|
      dump = ObjectSpace.dump(obj)
      assert_includes dump, '"wb_protected":true', "#{obj.class} should be WB-protected"
    end
  end

  def test_generational_write_barriers_survive_minor_gc_for_all_typed_data
    require 'stringio'
    port, _log = scripted_server { |_| ok_response('hello-wb') }

    easy = Curl::Easy.new("http://127.0.0.1:#{port}/old")
    multi = Curl::Multi.new
    pf = Curl::PostField.content('old_name', 'old_value')
    upload = Curl::Upload.new

    # Promote all four TypedData objects to the old generation.
    4.times { GC.start }

    # Assign fresh young objects into old-gen native VALUE slots.
    easy.reset
    easy.url = "http://127.0.0.1:#{port}/young"
    easy.headers['X-Gen'] = +"young-#{object_id}"
    young_easy = Curl::Easy.new("http://127.0.0.1:#{port}/young2")

    multi.add(easy)
    multi.add(young_easy)

    pf.name = +"pf_name_#{object_id}"
    pf.content = +"pf_content_#{object_id}"
    pf.content_type = +"text/plain"
    pf.local_file = +"local_#{object_id}"
    pf.remote_file = +"remote_#{object_id}"
    pf.set_content_proc { |_| +"dynamic_#{object_id}" }
    upload.stream = StringIO.new(+"upload_payload_#{object_id}")

    GC.start(full_mark: false)
    GC.verify_internal_consistency if GC.respond_to?(:verify_internal_consistency)

    multi.perform
    assert_equal 200, easy.response_code
    assert_equal 'hello-wb', easy.body_str
    assert_equal 200, young_easy.response_code
    assert_equal 'hello-wb', young_easy.body_str
    assert_equal "pf_name_#{object_id}", pf.name
    assert_equal "pf_content_#{object_id}", pf.content
    assert_equal "upload_payload_#{object_id}", upload.stream.read

    # Verify callback_error write barrier on an old-gen Easy handle.
    easy.on_body { |_| raise RuntimeError, +"young-cb-err-#{object_id}" }
    err = assert_raise(RuntimeError) { easy.perform }
    assert_equal "young-cb-err-#{object_id}", err.message
    GC.start(full_mark: false)
    GC.verify_internal_consistency if GC.respond_to?(:verify_internal_consistency)
  ensure
    multi.close if multi
  end

  def test_gc_compaction_during_active_multi
    omit('GC.verify_compaction_references unavailable') unless GC.respond_to?(:verify_compaction_references)

    port, _log = scripted_server { |_| ok_response('compact-ok' * 128) }
    multi = Curl::Multi.new
    easies = 3.times.map do |idx|
      e = Curl::Easy.new("http://127.0.0.1:#{port}/compact-#{idx}")
      e.headers['X-Idx'] = +"idx-#{idx}"
      e
    end

    compacted_in_body = false
    compacted_in_complete = false
    easies[0].on_body do |chunk|
      unless compacted_in_body
        compacted_in_body = true
        CurbTestGC.verify_compaction_references
      end
      chunk.bytesize
    end
    easies[0].on_complete do |completed|
      unless compacted_in_complete
        compacted_in_complete = true
        CurbTestGC.verify_compaction_references
      end
      assert_equal 200, completed.response_code
    end

    easies.each { |e| multi.add(e) }
    CurbTestGC.verify_compaction_references
    multi.perform
    assert compacted_in_body
    assert compacted_in_complete
    easies.each { |e| assert_equal 200, e.response_code }

    GC.verify_internal_consistency if GC.respond_to?(:verify_internal_consistency)
  ensure
    multi.close if multi
  end

  def test_postfield_and_upload_survive_compaction_and_transfers
    omit('GC.verify_compaction_references unavailable') unless GC.respond_to?(:verify_compaction_references)
    require 'stringio'

    pf_static = Curl::PostField.content(+'alpha', +'one=two&three')
    pf_dynamic = Curl::PostField.content(+'beta') { |_| +'from-proc' }
    easy = Curl::Easy.new(TestServlet.url)
    easy.multipart_form_post = true
    cloned = easy.clone

    upload_easy = Curl::Easy.new(TestServlet.url)
    upload_easy.put_data = StringIO.new(+'put-compaction-body')

    CurbTestGC.verify_compaction_references

    assert_equal 'alpha=one%3Dtwo%26three', pf_static.to_s
    cloned.http_post(pf_static, pf_dynamic)
    assert_equal 200, cloned.response_code
    assert_includes cloned.body_str, 'one=two&three'
    assert_includes cloned.body_str, 'from-proc'

    upload_easy.perform
    assert_equal 200, upload_easy.response_code
    assert_includes upload_easy.body_str, 'put-compaction-body'
    GC.verify_internal_consistency if GC.respond_to?(:verify_internal_consistency)
  ensure
    easy.close if easy
    cloned.close if cloned
    upload_easy.close if upload_easy
  end

  def test_empty_allowed_proxy_hosts_keeps_native_proxy_disabled
    omit('CURLOPT_OPENSOCKETFUNCTION not supported by this libcurl') unless Curl.const_defined?(:CURLOPT_OPENSOCKETFUNCTION)

    Curl.safe! do |config|
      config.network_policy = :public
      config.allowed_proxy_hosts = []
    end

    easy = Curl::Easy.new('http://1.1.1.1/')
    allow_proxy_value = :unset
    easy.define_singleton_method(:__curb_allow_proxy=) do |val|
      allow_proxy_value = val
      super(val)
    end
    easy.proxy_tunnel = true

    Curl.__send__(:apply_safety!, easy)
    assert_equal false, allow_proxy_value
    assert_equal '', easy.proxy_url
    assert_equal false, easy.proxy_tunnel?

    easy_with_proxy = Curl::Easy.new('http://1.1.1.1/')
    easy_with_proxy.proxy_url = 'http://proxy.example:3128'
    assert_raise(Curl::Err::UnsafeDestinationError) do
      Curl.__send__(:apply_safety!, easy_with_proxy)
    end

    # Even when allow_proxies is true, an explicit empty allowed_proxy_hosts list must fail closed.
    Curl.safe! do |config|
      config.network_policy = :public
      config.allow_proxies = true
      config.allowed_proxy_hosts = []
    end
    allow_proxy_value = :unset
    Curl.__send__(:apply_safety!, easy)
    assert_equal false, allow_proxy_value
  ensure
    Curl.__send__(:clear_safe!)
    easy.close if easy
    easy_with_proxy.close if easy_with_proxy
  end
end
