require File.expand_path(File.join(File.dirname(__FILE__), 'helper'))
class FooNoToS
  undef to_s
end

class FooBadToS
  def to_s
    42
  end
end

class TestCurbCurlEasy < Test::Unit::TestCase
  CONNECTION_INFO_METHODS = %i[
    last_effective_url response_code code primary_ip http_connect_code file_time
    total_time name_lookup_time connect_time app_connect_time pre_transfer_time
    start_transfer_time redirect_time redirect_count redirect_url downloaded_bytes
    uploaded_bytes download_speed upload_speed header_size request_size
    ssl_verify_result downloaded_content_length uploaded_content_length content_type
    os_errno num_connects cookielist ftp_entry_path
  ].freeze

  def test_uninitialized_handles_reject_native_operations
    subclass = Class.new(Curl::Easy) { def initialize; end }
    [Curl::Easy.allocate, subclass.new].each do |easy|
      methods = CONNECTION_INFO_METHODS + %i[reset close clone dup perform]
      methods.each do |method|
        next unless easy.respond_to?(method)
        error = assert_raise(Curl::Err::FailedInitError, method.to_s) { easy.public_send(method) }
        assert_match(/not initialized/, error.message)
      end
      [[:escape, "x"], [:unescape, "x"], [:setopt, Curl::CURLOPT_VERBOSE, true],
       [:http_post, "x"], [:http_put, "x"], [:http_patch, "x"]].each do |args|
        assert_raise(Curl::Err::FailedInitError, args.first.to_s) { easy.public_send(*args) }
      end
      multi = Curl::Multi.new
      begin
        assert_raise(Curl::Err::FailedInitError) { multi.add(easy) }
        assert_raise(Curl::Err::FailedInitError) { multi.send(:_remove, easy) }
      ensure
        multi.close
      end
    end
  end

  def test_allocated_handle_can_be_initialized
    easy = Curl::Easy.allocate
    easy.send(:initialize, $TEST_URL)
    easy.perform
    # libcurl normalizes file:///C:/ to file://C:/ on Windows.
    expected_url = WINDOWS ? $TEST_URL.sub(%r{\Afile:///}, "file://") : $TEST_URL
    assert_equal expected_url, easy.last_effective_url
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, easy.body_str)
  end

  def test_options_survive_gc_between_allocation_and_initialization
    subclass = Class.new(Curl::Easy) do
      attr_reader :initial_options

      def initialize(url)
        @initial_options = [self.url, proxy_url]
        super
      end
    end

    previous_stress = GC.stress
    begin
      GC.stress = true
      allocated = Curl::Easy.allocate
      initialized = subclass.new($TEST_URL)
    ensure
      GC.stress = previous_stress
    end

    assert_nil allocated.url
    assert_equal [nil, nil], initialized.initial_options
    assert_equal $TEST_URL, initialized.url
  end

  def test_connection_info_before_perform
    easy = Curl::Easy.new
    CONNECTION_INFO_METHODS.each do |method|
      next unless easy.respond_to?(method)
      assert_nothing_raised(method.to_s) { easy.public_send(method) }
    end
    assert_nil easy.last_effective_url
    assert_nil easy.content_type
    assert_equal 0, easy.response_code
  end

  def test_reinitialize_detaches_previous_handle
    easy = Curl::Easy.new($TEST_URL)
    easy.headers = { "X-Old" => "old" }
    multi = Curl::Multi.new
    multi.add(easy)
    easy.send(:initialize, $TEST_URL)
    assert_nil easy.multi
    assert_equal({}, easy.headers)
    multi.perform
    easy.perform
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, easy.body_str)
    multi.add(easy)
    multi.perform
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, easy.body_str)
  ensure
    multi.close if multi
  end

  [:initialize, :close, :reset].each do |operation|
    define_method("test_#{operation}_removes_multi_bookkeeping_before_readd") do
      easy = Curl::Easy.new($TEST_URL)
      multi = Curl::Multi.new
      multi.add(easy)
      easy.__send__(operation)

      assert_nil easy.multi
      assert_empty multi.requests
      assert_empty multi.__send__(:__curb_native_safety_signatures)

      easy.url = $TEST_URL
      multi.add(easy)
      assert_equal [easy], multi.requests.values
      multi.perform
      assert_match(/^# DO NOT REMOVE THIS COMMENT/, easy.body_str)
    ensure
      multi.close if multi
      easy.close if easy
    end
  end

  def test_reinitialize_during_callback_is_blocked
    easy = Curl::Easy.new($TEST_URL)
    easy.on_body do |data|
      error = assert_raise(RuntimeError) { easy.send(:initialize, $TEST_URL) }
      assert_match(/Cannot initialize an active curl handle/, error.message)
      data.bytesize
    end
    easy.perform
    easy.send(:initialize, $TEST_URL)
    easy.perform
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, easy.body_str)
  end

  def test_reinitialize_during_argument_coercion_is_blocked
    easy = Curl::Easy.new($TEST_URL)
    field = Object.new
    field.define_singleton_method(:to_s) { easy.send(:initialize, $TEST_URL); "a=b" }
    error = assert_raise(RuntimeError) { easy.http_post(field) }
    assert_match(/Cannot initialize an active curl handle/, error.message)
    easy.perform
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, easy.body_str)
  end

  def test_global_reset
    Curl.get($TEST_URL)
    # in a Timeout block you should reset the thread current handle 
    Curl.reset
  end

  def test_nested_easy_methods
    easy = Curl.get(TestServlet.url) {|http|
      res = Curl.get(TestServlet.url + '/not_here')
      assert_equal 404, res.code
    }
    assert_equal 200, easy.code
  end

  def test_perform_with_implicit_multi
    easy = Curl::Easy.new($TEST_URL)

    assert_nothing_raised { easy.perform }
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, easy.body_str)
  end

  def test_curlopt_resolve
    require 'resolv'
    uri = URI.parse(TestServlet.url)
    resolved_ip = Resolv.getaddress(uri.host)   # perform DNS lookup once
    mapping = "#{uri.host}:#{uri.port}:#{resolved_ip}"

    http = Curl::Easy.new(TestServlet.url)
    http.setopt(Curl::CURLOPT_RESOLVE, [mapping])

    http.get

    assert_match(/GET/, http.body)
  end

  def test_resolve_clear_keeps_handle_usable
    host = "curb.invalid"
    url = "http://#{host}:#{TestServlet.port}#{TestServlet.path}"
    mapping = "#{host}:#{TestServlet.port}:127.0.0.1"

    http = Curl::Easy.new(url)
    http.dns_cache_timeout = 0
    http.proxy_url = ""
    http.resolve = [mapping]
    http.get
    assert_match(/GET/, http.body)

    http.resolve = nil
    http.url = TestServlet.url
    http.get
    assert_match(/GET/, http.body)
  end

  # The default body/header buffers used to reserve 32 KB/16 KB up front, and
  # that capacity stayed attached to every returned string.
  def test_small_response_strings_do_not_retain_large_buffers
    require 'objspace'
    easy = Curl::Easy.new(TestServlet.url)
    easy.perform

    body = easy.body_str
    header = easy.header_str
    assert_operator body.bytesize, :>, 0
    assert_operator ObjectSpace.memsize_of(body), :<, 4096, 'body_str keeps excess capacity'
    assert_operator ObjectSpace.memsize_of(header), :<, 4096, 'header_str keeps excess capacity'
  end

  def test_large_response_body_is_complete
    require 'objspace'
    server = CurbTinyHTTPServer.new
    expected = CurbTinyHTTPServer.stream_body(64, 4096)
    easy = Curl::Easy.new(server.url('/stream/64/4096'))
    easy.perform
    assert_equal expected, easy.body_str
    assert_operator ObjectSpace.memsize_of(easy.body_str), :<, expected.bytesize + 4096
  ensure
    server.close if server
  end

  def test_curlopt_stderr_with_file
    # does not work with Tempfile directly
    path = Tempfile.new('curb_test_curlopt_stderr').path
    File.open(path, 'w') do |file|
      easy = Curl::Easy.new(TestServlet.url)
      easy.verbose = true
      easy.setopt(Curl::CURLOPT_STDERR, file)
      easy.perform
    end
    output = File.read(path)

    assert_match(/HTTP\/1\.1\ 200\ OK(?:\ )?/, output)
    assert_match('Host: 127.0.0.1:9129', output)
  end

  def test_curlopt_stderr_with_io
    tmp = Tempfile.new('curb_test_curlopt_stderr')
    path = tmp.path
    fd = IO.sysopen(path, 'w')
    io = IO.new(fd, 'w')
    io.sync = true

    easy = Curl::Easy.new(TestServlet.url)
    easy.verbose = true
    easy.setopt(Curl::CURLOPT_STDERR, io)
    easy.perform

    io.flush
    io.close
    output = File.read(path)

    assert_match(/HTTP\/1\.1\ 200\ OK(?:\ )?/, output)
    assert_match('Host: 127.0.0.1:9129', output)
  ensure
    tmp.close! if defined?(tmp) && tmp
  end

  def test_curlopt_stderr_gc_safe
    tmp = Tempfile.new('curb_test_curlopt_stderr_gc')
    path = tmp.path
    fd = IO.sysopen(path, 'w')
    io = IO.new(fd, 'w')

    easy = Curl::Easy.new(TestServlet.url)
    easy.verbose = true
    easy.setopt(Curl::CURLOPT_STDERR, io)

    # Drop our Ruby reference and force GC; curb should retain it internally
    io = nil
    GC.start

    easy.perform

    output = File.read(path)
    assert_match(/HTTP\/1\.1\ 200\ OK(?:\ )?/, output)
    assert_match('Host: 127.0.0.1:9129', output)
  ensure
    tmp.close! if defined?(tmp) && tmp
  end

  # libcurl used to write through the IO's own FILE*, which Ruby frees on
  # close. curb now owns a stream on a duplicate descriptor instead.
  def test_curlopt_stderr_survives_block_form_file_close
    tmp = Tempfile.new('curb_test_curlopt_stderr_closed')
    easy = Curl::Easy.new(TestServlet.url)
    easy.verbose = true
    File.open(tmp.path, 'w') { |file| easy.setopt(Curl::CURLOPT_STDERR, file) }

    2.times { easy.perform }

    output = File.read(tmp.path)
    assert_equal 2, output.scan(/HTTP\/1\.1 200 OK/).length
  ensure
    tmp.close! if tmp
  end

  def test_curlopt_stderr_survives_close_after_multi_add
    tmp = Tempfile.new('curb_test_curlopt_stderr_multi')
    file = File.open(tmp.path, 'w')
    easy = Curl::Easy.new(TestServlet.url)
    easy.verbose = true
    easy.setopt(Curl::CURLOPT_STDERR, file)
    multi = Curl::Multi.new
    multi.add(easy)
    file.close
    GC.start

    multi.perform

    assert_equal 200, easy.response_code
    assert_match(/HTTP\/1\.1 200 OK/, File.read(tmp.path))
  ensure
    multi.close if multi
    tmp.close! if tmp
  end

  def test_curlopt_stderr_clone_owns_its_stream
    tmp = Tempfile.new('curb_test_curlopt_stderr_clone')
    easy = Curl::Easy.new(TestServlet.url)
    easy.verbose = true
    File.open(tmp.path, 'w') { |file| easy.setopt(Curl::CURLOPT_STDERR, file) }
    copy = easy.clone

    # Releasing the original's stream must not affect the clone's.
    easy.close
    GC.start
    copy.perform

    assert_equal 200, copy.response_code
    assert_match(/HTTP\/1\.1 200 OK/, File.read(tmp.path))
  ensure
    tmp.close! if tmp
  end

  def test_curlopt_stderr_streams_are_released
    fd_dir = '/proc/self/fd'
    omit('needs /proc/self/fd to count open descriptors') unless File.directory?(fd_dir)
    tmp = Tempfile.new('curb_test_curlopt_stderr_release')
    file = File.open(tmp.path, 'w')
    easy = Curl::Easy.new(TestServlet.url)
    before = Dir.children(fd_dir).length

    # Replacement, reset, and close each release curb's descriptor.
    20.times { easy.setopt(Curl::CURLOPT_STDERR, file) }
    easy.reset
    easy.setopt(Curl::CURLOPT_STDERR, file)
    easy.close
    easy.setopt(Curl::CURLOPT_STDERR, file)
    easy.clone.close
    easy.close

    assert_equal before, Dir.children(fd_dir).length
  ensure
    file.close if file && !file.closed?
    tmp.close! if tmp
  end

  def test_curlopt_stderr_rejects_unwritable_io
    tmp = Tempfile.new('curb_test_curlopt_stderr_readonly')
    File.open(tmp.path, 'r') do |file|
      assert_raise(IOError) { Curl::Easy.new.setopt(Curl::CURLOPT_STDERR, file) }
    end
  ensure
    tmp.close! if tmp
  end

  def test_head_request_no_body_and_no_timeout
    # Ensure a HEAD request completes and does not attempt to read a body
    # even when the server advertises a Content-Length.
    easy = nil
    assert_nothing_raised do
      easy = Curl.http(:HEAD, TestServlet.url)
    end
    assert_not_nil easy
    # Header string should contain the HTTP status line.
    assert_match(/HTTP\/1\.1\s\d+\s/, easy.header_str.to_s)
    # Body should be empty for HEAD requests (libcurl won't call the write callback).
    assert_equal "", easy.body_str.to_s
  end

  def test_head_request_restores_easy_state_after_callback_exception
    easy = Curl::Easy.new(TestServlet.url)
    easy.on_complete { raise "head complete blew up" }

    error = assert_raise(Curl::Err::AbortedByCallbackError) { easy.http("HEAD") }
    assert_equal "head complete blew up", error.message

    easy.on_complete { |_curl| }
    easy.perform

    assert_equal "GET", easy.body_str
  end

  def test_patch_request_does_not_leak_custom_method_to_next_perform
    easy = Curl::Easy.new(TestServlet.url)

    easy.http_patch("a=b")
    assert_equal "PATCH\na=b", easy.body_str

    easy.perform
    assert_equal "GET", easy.body_str
  end

  def test_put_request_does_not_leak_custom_method_to_next_perform
    easy = Curl::Easy.new(TestServlet.url)

    easy.http_put("payload")
    assert_equal "PUT\npayload", easy.body_str

    easy.perform
    assert_equal "GET", easy.body_str
  end

  def test_failed_put_data_setup_does_not_leave_easy_in_upload_mode
    easy = Curl::Easy.new(TestServlet.url)
    easy.headers = ["X-Test: true"]

    assert_raise(RuntimeError) { easy.put_data = "payload" }

    easy.headers = {}
    easy.perform
    assert_equal "GET", easy.body_str
  end

  def test_perform_releases_failed_implicit_multi_without_follow_up_easy_perform
    Curl::Easy.reset_thread_multi!
    Curl::Easy.flush_deferred_multi_closes
    assert_equal 0, Curl::Easy.deferred_multi_closes.length

    easy, implicit_multi = capture_failed_implicit_multi_cleanup_state

    assert_nil easy.multi
    assert_equal({}, implicit_multi.requests)
    assert_equal false, implicit_multi.instance_variable_get(:@deferred_close)
    assert_equal 0, Curl::Easy.deferred_multi_closes.length
  ensure
    easy.multi = nil if defined?(easy) && easy
    implicit_multi.close if defined?(implicit_multi) && implicit_multi
    Curl::Easy.reset_thread_multi!
    Curl::Easy.flush_deferred_multi_closes
  end

  def test_deferred_multi_closes_stay_with_their_owner_thread_across_retry
    Curl::Easy.flush_deferred_multi_closes(all_threads: true)
    multi = deferred_close_stub_multi(failures: 1)

    Curl::Easy.defer_multi_close(multi, nil)

    Curl::Easy.flush_deferred_multi_closes
    assert_equal 1, multi.close_attempts
    assert_equal true, multi.instance_variable_get(:@deferred_close)
    assert_equal 1, Curl::Easy.deferred_multi_closes.length

    Thread.new { Curl::Easy.flush_deferred_multi_closes }.join
    assert_equal 1, multi.close_attempts
    assert_equal true, multi.instance_variable_get(:@deferred_close)
    assert_equal 1, Curl::Easy.deferred_multi_closes.length

    Curl::Easy.flush_deferred_multi_closes
    assert_equal 2, multi.close_attempts
    assert_equal true, multi.closed?
    assert_equal false, multi.instance_variable_get(:@deferred_close)
    assert_equal 0, Curl::Easy.deferred_multi_closes.length
  ensure
    Curl::Easy.flush_deferred_multi_closes(all_threads: true)
  end

  def capture_created_multis
    created_multis = []
    multi_singleton = class << Curl::Multi; self; end

    multi_singleton.__send__(:alias_method, :__curb_test_original_new, :new)
    multi_singleton.__send__(:define_method, :new) do |*args, &block|
      multi = __curb_test_original_new(*args, &block)
      created_multis << multi
      multi
    end

    yield created_multis
  ensure
    if defined?(multi_singleton) && multi_singleton.method_defined?(:__curb_test_original_new)
      multi_singleton.__send__(:remove_method, :new)
      multi_singleton.__send__(:alias_method, :new, :__curb_test_original_new)
      multi_singleton.__send__(:remove_method, :__curb_test_original_new)
    end
  end

  def capture_failed_implicit_multi_cleanup_state
    created_multis = nil
    easy = nil

    capture_created_multis do |captured_multis|
      created_multis = captured_multis
      easy = Curl::Easy.new(TestServlet.url)
      easy.on_complete { raise "complete blew up" }

      error = assert_raise(Curl::Err::AbortedByCallbackError) { easy.perform }
      assert_equal "complete blew up", error.message
    end

    assert_equal 1, created_multis.length, "test should observe one implicit multi created by Easy#perform"

    [easy, created_multis.first]
  end

  def deferred_close_stub_multi(failures:)
    Object.new.tap do |multi|
      requests = {}
      remaining_failures = failures
      close_attempts = 0
      closed = false

      multi.define_singleton_method(:requests) { requests }
      multi.define_singleton_method(:_close) do
        close_attempts += 1
        if remaining_failures.positive?
          remaining_failures -= 1
          raise "close failed"
        end

        closed = true
      end
      multi.define_singleton_method(:close_attempts) { close_attempts }
      multi.define_singleton_method(:closed?) { closed }
    end
  end

  def test_perform_restores_explicit_multi_after_callback_error
    multi = Curl::Multi.new
    easy = Curl::Easy.new(TestServlet.url)
    easy.multi = multi
    easy.on_complete { raise "complete blew up" }

    error = assert_raise(Curl::Err::AbortedByCallbackError) { easy.perform }
    assert_equal "complete blew up", error.message
    assert_same multi, easy.multi
    assert_equal({}, multi.requests)

    easy.on_complete { |_curl| }
    easy.perform

    assert_same multi, easy.multi
    assert_equal "GET", easy.body_str
  ensure
    easy.multi = nil if defined?(easy) && easy && easy.multi.equal?(multi)
    multi.close if defined?(multi) && multi
  end

  def test_perform_discards_shared_implicit_multi_after_callback_error
    Curl::Multi.autoclose = false
    Curl::Easy.reset_thread_multi!

    seen_multis = []
    easy = Curl::Easy.new(TestServlet.url)
    easy.on_complete { |c| seen_multis << c.multi }
    easy.perform
    assert_nil easy.multi
    assert_equal 1, seen_multis.length

    easy.on_complete { raise "complete blew up" }
    error = assert_raise(Curl::Err::AbortedByCallbackError) { easy.perform }
    assert_equal "complete blew up", error.message
    assert_nil easy.multi
    assert_equal({}, seen_multis.first.requests)

    # Next perform recovers cleanly on a fresh shared thread multi.
    easy.on_complete { |c| seen_multis << c.multi }
    easy.perform

    assert_nil easy.multi
    assert_equal 2, seen_multis.length
    assert_not_same seen_multis[0], seen_multis[1]
    assert_equal "GET", easy.body_str
  ensure
    easy.multi = nil if defined?(easy) && easy
    Curl::Easy.reset_thread_multi!
    Curl::Multi.autoclose = false
  end

  def test_close_clears_explicit_idle_easy_multi_reference
    easy = Curl::Easy.new($TEST_URL)
    multi = Curl::Multi.new
    easy.multi = multi

    assert_same multi, easy.multi
    assert_equal({}, multi.requests)

    multi.close

    assert_nil easy.multi
  end

  def test_implicit_perform_leaves_easy_multi_nil_and_reset_thread_multi_closes_pool
    Curl::Multi.autoclose = false
    Curl::Easy.reset_thread_multi!

    seen_multi = nil
    easy = Curl::Easy.new($TEST_URL)
    easy.on_complete { |c| seen_multi = c.multi }
    easy.perform

    assert_not_nil seen_multi
    assert_nil easy.multi
    assert_equal({}, seen_multi.requests)
    assert_equal true, Curl::Easy.reset_thread_multi!
    assert_equal false, Curl::Easy.reset_thread_multi!
  ensure
    Curl::Easy.reset_thread_multi!
    Curl::Multi.autoclose = false
  end

  def test_multi_assignment_rejects_non_multi_objects
    easy = Curl::Easy.new($TEST_URL)

    error = assert_raise(TypeError) { easy.multi = Object.new }

    assert_match(/Curl::Multi/, error.message)
    assert_nil easy.multi
  end

  def test_perform_can_reuse_explicit_multi_when_autoclose_is_enabled
    Curl::Multi.autoclose = true
  
    easy = Curl::Easy.new(TestServlet.url)
    multi = Curl::Multi.new
  
    easy.multi = multi
    easy.perform
  
    assert_nil easy.multi
    assert_equal({}, multi.requests)
  
    easy.multi = multi
    easy.perform
  
    assert_nil easy.multi
    assert_equal({}, multi.requests)
    assert_equal "GET", easy.body_str
  ensure
    easy.multi = nil if defined?(easy) && easy
    multi.close if defined?(multi) && multi
    Curl::Multi.autoclose = false
  end

  def test_perform_reraises_on_body_exception_for_frozen_easy
    easy = Curl::Easy.new($TEST_URL)
    callback_error = Class.new(RuntimeError)
    easy.on_body { raise callback_error, "body blew up" }
    easy.freeze
  
    error = assert_raise(callback_error) { easy.perform }
  
    assert_equal "body blew up", error.message
  end

  def test_perform_shares_implicit_multi_pool_across_one_shot_requests
    Curl::Multi.autoclose = false
    Curl::Easy.reset_thread_multi!

    seen = []
    e1 = Curl::Easy.new(TestServlet.url)
    e1.on_complete { |c| seen << c.multi }
    e1.perform
    assert_nil e1.multi

    e2 = Curl::Easy.new(TestServlet.url)
    e2.on_complete { |c| seen << c.multi }
    e2.perform
    assert_nil e2.multi

    assert_equal 2, seen.length
    assert_same seen[0], seen[1]
    assert_equal "GET", e2.body_str
  ensure
    Curl::Easy.reset_thread_multi!
    Curl::Multi.autoclose = false
  end

  def test_perform_uses_private_multi_for_nested_perform_inside_callback
    Curl::Multi.autoclose = false
    Curl::Easy.reset_thread_multi!

    outer_multi = nil
    inner_multi = nil

    outer = Curl::Easy.new(TestServlet.url)
    outer.on_complete do |c|
      outer_multi = c.multi
      inner = Curl::Easy.new(TestServlet.url)
      inner.on_complete { |ic| inner_multi = ic.multi }
      inner.perform
      assert_nil inner.multi
      assert_equal "GET", inner.body_str
    end
    outer.perform

    assert_not_nil outer_multi
    assert_not_nil inner_multi
    assert_not_same outer_multi, inner_multi
    assert_nil outer.multi

    # Shared pool remains healthy after nested perform completes.
    after_multi = nil
    follow = Curl::Easy.new(TestServlet.url)
    follow.on_complete { |c| after_multi = c.multi }
    follow.perform
    assert_same outer_multi, after_multi
  ensure
    Curl::Easy.reset_thread_multi!
    Curl::Multi.autoclose = false
  end

  def test_perform_discards_inherited_thread_multi_after_fork
    omit('Process.fork is unavailable') unless Process.respond_to?(:fork)

    Curl::Multi.autoclose = false
    Curl::Easy.reset_thread_multi!

    parent_multi_id = nil
    e1 = Curl::Easy.new(TestServlet.url)
    e1.on_complete { |c| parent_multi_id = c.multi.object_id }
    e1.perform
    assert_not_nil parent_multi_id

    rd, wr = IO.pipe
    pid = fork do
      rd.close
      child_multi_id = nil
      ce = Curl::Easy.new(TestServlet.url)
      ce.on_complete { |c| child_multi_id = c.multi.object_id }
      ce.perform
      wr.write("#{child_multi_id}:#{ce.body_str}")
      wr.close
      exit!(0)
    end
    wr.close
    result = rd.read
    rd.close
    Process.wait(pid)

    child_id_str, body = result.split(':', 2)
    assert_equal "GET", body
    assert_not_equal parent_multi_id, child_id_str.to_i
  ensure
    Curl::Easy.reset_thread_multi!
    Curl::Multi.autoclose = false
  end

  def test_curlopt_stderr_fails_with_tempdir
    Tempfile.open('curb_test_curlopt_stderr') do |tempfile|
      easy = Curl::Easy.new(TestServlet.url)

      assert_raise(TypeError) do
        easy.setopt(Curl::CURLOPT_STDERR, tempfile)
      end
    end
  end

  def test_curlopt_stderr_fails_with_stringio
    stringio = StringIO.new
    easy = Curl::Easy.new(TestServlet.url)

    assert_raise(TypeError) do
      easy.setopt(Curl::CURLOPT_STDERR, stringio)
    end
  end

  def test_curlopt_stderr_fails_with_string
    string = String.new
    easy = Curl::Easy.new(TestServlet.url)

    assert_raise(TypeError) do
      easy.setopt(Curl::CURLOPT_STDERR, string)
    end
  end

  def test_exception
    begin
      Curl.get('NOT_FOUND_URL')
    rescue
      assert true
    rescue Exception
      assert false, "We should raise StandardError"
    end
  end

  def test_threads
    t = []
    5.times do
      t << Thread.new do
        5.times do
          c = Curl.get($TEST_URL)
          assert_match(/^# DO NOT REMOVE THIS COMMENT/, c.body_str)
          assert_match(/^# DO NOT REMOVE THIS COMMENT/, c.body)
        end
      end
    end

    t.each {|x| x.join }
  end

  def test_class_perform_01   
    assert_instance_of Curl::Easy, c = Curl::Easy.perform($TEST_URL)
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, c.body_str)
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, c.body)
  end    

  def test_class_perform_02
    data = String.new
    assert_instance_of Curl::Easy, c = Curl::Easy.perform($TEST_URL) { |curl| curl.on_body { |d| data << d; d.length } }    

    assert_nil c.body_str
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, data)
  end    

  def test_class_perform_03
    assert_raise(Curl::Err::CouldntReadError) { Curl::Easy.perform($TEST_URL + "nonexistent") }
  end    
  
  def test_new_01
    c = Curl::Easy.new
    assert_equal Curl::Easy, c.class
    assert_nil c.url
    assert_nil c.body_str
    assert_nil c.header_str
  end

  def test_new_02
    c = Curl::Easy.new($TEST_URL)
    assert_equal $TEST_URL, c.url
  end
  
  def test_new_03
    blk = lambda { |i| i.length }
    
    c = Curl::Easy.new do |curl|
      curl.on_body(&blk)
    end
    
    assert_nil c.url    
    assert_equal blk, c.on_body   # sets handler nil, returns old handler
    assert_equal nil, c.on_body
  end
    
  def test_new_04
    blk = lambda { |i| i.length }
    
    c = Curl::Easy.new($TEST_URL) do |curl|
      curl.on_body(&blk)
    end
    
    assert_equal $TEST_URL, c.url
    assert_equal blk, c.on_body   # sets handler nil, returns old handler
    assert_equal nil, c.on_body
  end

  class Foo < Curl::Easy ; end
  def test_new_05
    # can use Curl::Easy as a base class
    c = Foo.new
    assert_equal Foo, c.class
    c.url = $TEST_URL
    c.perform
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, c.body_str)
  end

  # test invalid use of new
  def test_new_06
    Curl::Easy.new(TestServlet.url) do|curl|
      curl.http_post
      assert_equal "POST\n", curl.body_str
    end
  end

  def test_escape
    c = Curl::Easy.new
    assert_equal "", c.escape("")
    
    assert_equal "one%20two", c.escape('one two')
    assert_equal "one%00two%20three", c.escape("one\000two three")    
  end
  
  def test_unescape
    c = Curl::Easy.new
    assert_equal "", c.unescape("")
    
    assert_equal "one two", c.unescape('one%20two')
    
    # prior to 7.15.4 embedded nulls cannot be unescaped
    if Curl::VERNUM >= 0x070f04
      assert_equal "one\000two three", c.unescape("one%00two%20three")
    end
  end

  def test_url_conversion_rejects_lengths_larger_than_libcurl_int
    int_size = [0].pack('i!').bytesize
    omit('Ruby string lengths fit in int on this platform') if [0].pack('l!').bytesize <= int_size
    omit('set CURB_LARGE_STRING_TESTS=1 to allocate an INT_MAX + 1 byte string') unless ENV['CURB_LARGE_STRING_TESTS'] == '1'

    oversized = "a" * (1 << (int_size * 8 - 1))
    easy = Curl::Easy.new
    assert_raise(RangeError) { easy.escape(oversized) }
    assert_raise(RangeError) { easy.unescape(oversized) }
    assert_raise(RangeError) { Curl::PostField.content(oversized, "v").to_s }
    assert_raise(RangeError) { Curl::PostField.content("k", oversized).to_s }
  end

  def test_escape_with_non_string_to_s_result_does_not_crash
    c = Curl::Easy.new
    result = nil
    # #to_s returning a non-String (42, a Fixnum) makes rb_obj_as_string
    # fall back to the default Object#to_s representation rather than "42" -
    # the point of this test is that it doesn't crash, not the exact value.
    assert_nothing_raised { result = c.escape(FooBadToS.new) }
    assert_kind_of String, result
  end

  def test_unescape_with_non_string_to_s_result_raises_type_error
    c = Curl::Easy.new
    # unescape expects an actual String (or something #to_str-coercible);
    # it must raise cleanly rather than crash on a bad #to_s.
    assert_raise(TypeError) { c.unescape(FooBadToS.new) }
  end

  def test_headers
    c = Curl::Easy.new($TEST_URL)
    
    assert_equal({}, c.headers)
    c.headers = "Expect:"
    assert_equal "Expect:", c.headers
    c.headers = ["Expect:", "User-Agent: myapp-0.0.0"]
    assert_equal ["Expect:", "User-Agent: myapp-0.0.0"], c.headers
  end    

  def test_get_01   
    c = Curl::Easy.new($TEST_URL)    
    assert_equal true, c.http_get
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, c.body_str)
  end    

  def test_get_02
    data = String.new
    c = Curl::Easy.new($TEST_URL) do |curl|
      curl.on_body { |d| data << d; d.length }
    end
    
    assert_equal true, c.http_get    
    
    assert_nil c.body_str
    assert_match(/^# DO NOT REMOVE THIS COMMENT/, data)
  end    

  def test_get_03
    c = Curl::Easy.new($TEST_URL + "nonexistent")        
    assert_raise(Curl::Err::CouldntReadError) { c.http_get }
    assert_equal "", c.body_str
    assert_equal "", c.header_str
  end    


  def test_last_effective_url_01
    omit('Windows file URL semantics differ') if WINDOWS
    c = Curl::Easy.new($TEST_URL)
    
    assert_equal $TEST_URL, c.url
    assert_nil c.last_effective_url
    
    assert c.http_get
    
    assert_equal c.url, c.last_effective_url
    c.url = "file://some/new.url"
    
    assert_not_equal c.last_effective_url, c.url
  end

  def test_http_get_block
    curl = Curl::Easy.http_get(TestServlet.url) do|c|
      c.follow_location = true
      c.max_redirects = 3
    end
    assert_equal curl.url, curl.last_effective_url
    assert_equal 'GET', curl.body_str
  end
  
  def test_local_port_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.local_port    
    assert_nil c.local_port_range
    assert_nil c.proxy_port
    
    c.local_port = 88

    assert_equal 88, c.local_port  
    assert_nil c.local_port_range
    assert_nil c.proxy_port
    
    c.local_port = nil

    assert_nil c.local_port  
    assert_nil c.local_port_range
    assert_nil c.proxy_port
  end
  
  def test_local_port_02
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.local_port    
    assert_raise(ArgumentError) { c.local_port = 0 }
    assert_raise(ArgumentError) { c.local_port = 65536 }
    assert_raise(ArgumentError) { c.local_port = -1 }
  end
  
  def test_local_port_range_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.local_port_range
    assert_nil c.local_port
    assert_nil c.proxy_port

    c.local_port_range = 88
    assert_equal 88, c.local_port_range
    assert_nil c.local_port
    assert_nil c.proxy_port
    
    c.local_port_range = nil
    
    assert_nil c.local_port_range
    assert_nil c.local_port
    assert_nil c.proxy_port
  end
  
  def test_local_port_range_02
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.local_port_range    
    assert_raise(ArgumentError) { c.local_port_range = 0 }
    assert_raise(ArgumentError) { c.local_port_range = 65536 }
    assert_raise(ArgumentError) { c.local_port_range = -1 }
  end
  
  def test_proxy_url_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_equal $TEST_URL, c.url
    assert_nil c.proxy_url
    
    c.proxy_url = "http://some.proxy"    

    assert_equal $TEST_URL, c.url
    assert_equal "http://some.proxy", c.proxy_url
 
    c.proxy_url = nil
    assert_equal $TEST_URL, c.url
    assert_nil c.proxy_url
  end
  
  def test_proxy_port_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.local_port
    assert_nil c.local_port_range    
    assert_nil c.proxy_port    
    
    c.proxy_port = 88

    assert_equal 88, c.proxy_port  
    assert_nil c.local_port
    assert_nil c.local_port_range
    
    c.proxy_port = nil
    assert_nil c.proxy_port  
    assert_nil c.local_port
    assert_nil c.local_port_range
  end
  
  def test_proxy_port_02
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.proxy_port    
    assert_raise(ArgumentError) { c.proxy_port = 0 }
    assert_raise(ArgumentError) { c.proxy_port = 65536 }
    assert_raise(ArgumentError) { c.proxy_port = -1 }
  end
  
  def test_proxy_type_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.proxy_type
    
    c.proxy_type = 3
    assert_equal 3, c.proxy_type
    
    c.proxy_type = nil
    assert_nil c.proxy_type
  end
  
  def test_http_auth_types_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.http_auth_types
    
    c.http_auth_types = 3
    assert_equal 3, c.http_auth_types
    
    c.http_auth_types = nil
    assert_nil c.http_auth_types
  end

  def test_http_auth_types_with_non_string_to_s_result_does_not_crash
    c = Curl::Easy.new
    assert_nothing_raised { c.http_auth_types = FooBadToS.new }
    assert_nothing_raised { c.http_auth_types = [FooBadToS.new, :basic] }
    assert_equal Curl::CURLAUTH_BASIC, c.http_auth_types
  end

  def test_http_auth_types_array_of_symbols
    c = Curl::Easy.new
    c.http_auth_types = [:basic, :digest]
    assert_equal Curl::CURLAUTH_BASIC | Curl::CURLAUTH_DIGEST, c.http_auth_types

    c.send(:http_auth_types=, :basic, :ntlm)
    assert_equal Curl::CURLAUTH_BASIC | Curl::CURLAUTH_NTLM, c.http_auth_types
  end

  def test_proxy_auth_types_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.proxy_auth_types
    
    c.proxy_auth_types = 3
    assert_equal 3, c.proxy_auth_types
    
    c.proxy_auth_types = nil
    assert_nil c.proxy_auth_types
  end

  def test_proxy_auth_types_symbols
    c = Curl::Easy.new

    c.proxy_auth_types = :basic
    assert_equal Curl::CURLAUTH_BASIC, c.proxy_auth_types

    c.proxy_auth_types = [:basic, :ntlm]
    assert_equal Curl::CURLAUTH_BASIC | Curl::CURLAUTH_NTLM, c.proxy_auth_types

    c.send(:proxy_auth_types=, :basic, :digest)
    assert_equal Curl::CURLAUTH_BASIC | Curl::CURLAUTH_DIGEST, c.proxy_auth_types

    assert_nothing_raised { c.proxy_auth_types = [FooBadToS.new, :basic] }
    assert_equal Curl::CURLAUTH_BASIC, c.proxy_auth_types
  end

  def test_max_redirects_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.max_redirects
    
    c.max_redirects = 3
    assert_equal 3, c.max_redirects
    
    c.max_redirects = nil
    assert_nil c.max_redirects
  end

  def test_timeout_with_floats
    c = Curl::Easy.new($TEST_URL)

    c.timeout = 1.5
    assert_equal 1500, c.timeout_ms
    assert_equal 1.5, c.timeout
  end

  def test_timeout_with_negative
    c = Curl::Easy.new($TEST_URL)

    c.timeout = -1.5
    assert_equal 0, c.timeout
    assert_equal 0, c.timeout_ms

    c.timeout = -4.8
    assert_equal 0, c.timeout
    assert_equal 0, c.timeout_ms
  end

  def test_timeout_01
    c = Curl::Easy.new($TEST_URL)

    assert_equal 0, c.timeout

    c.timeout = 3
    assert_equal 3, c.timeout

    c.timeout = 0
    assert_equal 0, c.timeout
  end

  def test_timeout_ms_01
    c = Curl::Easy.new($TEST_URL)

    assert_equal 0, c.timeout_ms

    c.timeout_ms = 100
    assert_equal 100, c.timeout_ms

    c.timeout_ms = nil
    assert_equal 0, c.timeout_ms
  end

  def test_timeout_ms_with_floats
    c = Curl::Easy.new($TEST_URL)

    c.timeout_ms = 55.5
    assert_equal 55, c.timeout_ms
    assert_equal 0.055, c.timeout
  end

  def test_timeout_ms_with_negative
    c = Curl::Easy.new($TEST_URL)

    c.timeout_ms = -1.5
    assert_equal 0, c.timeout
    assert_equal 0, c.timeout_ms

    c.timeout_ms = -4.8
    assert_equal 0, c.timeout
    assert_equal 0, c.timeout_ms
  end

  def test_connect_timeout_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.connect_timeout
    
    c.connect_timeout = 3
    assert_equal 3, c.connect_timeout
    
    c.connect_timeout = nil
    assert_nil c.connect_timeout
  end

  def test_connect_timeout_ms_01
    c = Curl::Easy.new($TEST_URL)

    assert_nil c.connect_timeout_ms

    c.connect_timeout_ms = 100
    assert_equal 100, c.connect_timeout_ms

    c.connect_timeout_ms = nil
    assert_nil c.connect_timeout_ms
  end

  def test_ftp_response_timeout_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.ftp_response_timeout
    
    c.ftp_response_timeout = 3
    assert_equal 3, c.ftp_response_timeout
    
    c.ftp_response_timeout = nil
    assert_nil c.ftp_response_timeout
  end
  
  def test_dns_cache_timeout_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_equal 60, c.dns_cache_timeout
    
    c.dns_cache_timeout = nil
    assert_nil c.dns_cache_timeout
    
    c.dns_cache_timeout = 30
    assert_equal 30, c.dns_cache_timeout
  end
  
  def test_low_speed_limit_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.low_speed_limit
    
    c.low_speed_limit = 3
    assert_equal 3, c.low_speed_limit
    
    c.low_speed_limit = nil
    assert_nil c.low_speed_limit
  end
  
  def test_low_speed_time_01
    c = Curl::Easy.new($TEST_URL)
    
    assert_nil c.low_speed_time
    
    c.low_speed_time = 3
    assert_equal 3, c.low_speed_time
    
    c.low_speed_time = nil
    assert_nil c.low_speed_time
  end
  
  def test_on_body
    blk = lambda { |i| i.length }
    
    c = Curl::Easy.new    
    c.on_body(&blk)
    
    assert_equal blk, c.on_body   # sets handler nil, returns old handler
    assert_equal nil, c.on_body
  end

  def test_inspect_with_no_url
    c = Curl::Easy.new
    assert_equal '#<Curl::Easy>', c.inspect
  end
  
  def test_inspect_with_short_url
    c = Curl::Easy.new('http://www.google.com/')
    assert_equal "#<Curl::Easy http://www.google.com/>", c.inspect
  end
  
  def test_inspect_truncates_to_64_chars
    base_url      = 'http://www.google.com/'
    truncated_url = base_url + 'x' * (64 - '#<Curl::Easy >'.size - base_url.size)
    long_url      = truncated_url + 'yyyy'
    c = Curl::Easy.new(long_url)
    assert_equal 64, c.inspect.size
    assert_equal "#<Curl::Easy #{truncated_url}>", c.inspect
  end
  
  def test_on_header
    blk = lambda { |i| i.length }
    
    c = Curl::Easy.new    
    c.on_header(&blk)
    
    assert_equal blk, c.on_header   # sets handler nil, returns old handler
    assert_equal nil, c.on_header
  end
  
  def test_on_progress
    blk = lambda { |*args| true }
    
    c = Curl::Easy.new    
    c.on_progress(&blk)
    
    assert_equal blk, c.on_progress   # sets handler nil, returns old handler
    assert_equal nil, c.on_progress
  end
  
  def test_on_debug
    blk = lambda { |*args| true }
    
    c = Curl::Easy.new    
    c.on_debug(&blk)
    
    assert_equal blk, c.on_debug   # sets handler nil, returns old handler
    assert_equal nil, c.on_debug
  end
  
  def test_proxy_tunnel
    c = Curl::Easy.new    
    assert !c.proxy_tunnel?
    assert c.proxy_tunnel = true
    assert c.proxy_tunnel?
  end
  
  def test_fetch_file_time
    c = Curl::Easy.new    
    assert !c.fetch_file_time?
    assert c.fetch_file_time = true
    assert c.fetch_file_time?
  end
  
  def test_ssl_verify_peer
    c = Curl::Easy.new    
    assert c.ssl_verify_peer?
    assert !c.ssl_verify_peer = false
    assert !c.ssl_verify_peer?
  end
  
  def test_ssl_verify_host
    c = Curl::Easy.new    
    assert c.ssl_verify_host?
    c.ssl_verify_host = 0
    c.ssl_verify_host = false
    assert !c.ssl_verify_host?
  end
  
  def test_header_in_body
    c = Curl::Easy.new    
    assert !c.header_in_body?
    assert c.header_in_body = true
    assert c.header_in_body?
  end
  
  def test_use_netrc
    c = Curl::Easy.new    
    assert !c.use_netrc?
    assert c.use_netrc = true
    assert c.use_netrc?
  end
  
  def test_follow_location
    c = Curl::Easy.new    
    assert !c.follow_location?
    assert c.follow_location = true
    assert c.follow_location?
  end
  
  def test_unrestricted_auth
    c = Curl::Easy.new    
    assert !c.unrestricted_auth?
    assert c.unrestricted_auth = true
    assert c.unrestricted_auth?
  end  
  
  def test_multipart_form_post
    c = Curl::Easy.new
    assert !c.multipart_form_post?
    assert c.multipart_form_post = true
    assert c.multipart_form_post?
  end

  def test_ignore_content_length
    c = Curl::Easy.new
    assert !c.ignore_content_length?
    assert c.ignore_content_length = true
    assert c.ignore_content_length?
  end

  def test_resolve_mode
    c = Curl::Easy.new
    assert_equal :auto, c.resolve_mode
    c.resolve_mode = :ipv4
    assert_equal :ipv4, c.resolve_mode 
    c.resolve_mode = :ipv6
    assert_equal :ipv6, c.resolve_mode 

    assert_raises(ArgumentError) { c.resolve_mode = :bad }
  end

  def test_http_version_accessors
    c = Curl::Easy.new
    assert_equal Curl::HTTP_NONE, c.http_version

    c.http_version = Curl::HTTP_1_1
    assert_equal Curl::HTTP_1_1, c.http_version

    if Curl.const_defined?(:HTTP_2TLS)
      c.http_version = Curl::HTTP_2TLS
      assert_equal Curl::HTTP_2TLS, c.http_version
    end

    if Curl.const_defined?(:HTTP_2_PRIOR_KNOWLEDGE)
      c.http_version = Curl::HTTP_2_PRIOR_KNOWLEDGE
      assert_equal Curl::HTTP_2_PRIOR_KNOWLEDGE, c.http_version
    end

    c.http_version = nil
    assert_equal Curl::HTTP_NONE, c.http_version
  end

  def test_enable_cookies
    c = Curl::Easy.new
    assert !c.enable_cookies?
    assert c.enable_cookies = true
    assert c.enable_cookies?
  end

  def test_cookies_option
    c = Curl::Easy.new
    assert_nil c.cookies
    assert_equal "name1=content1; name2=content2;", c.cookies = "name1=content1; name2=content2;"
    assert_equal "name1=content1; name2=content2;", c.cookies
  end

  def test_cookiefile
    c = Curl::Easy.new
    assert_nil c.cookiefile
    assert_equal "some.file", c.cookiefile = "some.file"
    assert_equal "some.file", c.cookiefile       
  end

  def test_cookiejar
    c = Curl::Easy.new
    assert_nil c.cookiejar
    assert_equal "some.file", c.cookiejar = "some.file"
    assert_equal "some.file", c.cookiejar        
  end

  def test_cookielist
    c = Curl::Easy.new TestServlet.url
    c.enable_cookies = true
    c.post_body = URI.encode_www_form('c' => 'somename=somevalue')
    assert_nil c.cookielist
    c.perform
    assert_match(/somevalue/, c.cookielist.join(''))
  end

  def test_on_success
    curl = Curl::Easy.new($TEST_URL)    
    on_success_called = false
    curl.on_success {|c|
      on_success_called = true
      assert_not_nil c.body
      assert_match(/Content-Length: /, c.head)
      assert_match(/^# DO NOT REMOVE THIS COMMENT/, c.body)
    }
    curl.perform
    assert on_success_called, "Success handler not called" 
  end

  def test_on_success_with_on_failure
    curl = Curl::Easy.new(TestServlet.url + '/error')
    on_failure_called = false
    curl.on_success {|c| } # make sure we get the failure call even though this handler is defined
    curl.on_failure {|c,code| on_failure_called = true }
    curl.perform
    assert_equal 500, curl.response_code
    assert on_failure_called, "Failure handler not called" 
  end

  def test_on_success_with_on_missing
    curl = Curl::Easy.new(TestServlet.url + '/not_here')
    on_missing_called = false
    curl.on_success {|c| } # make sure we get the missing call even though this handler is defined
    curl.on_missing {|c,code| on_missing_called = true }
    curl.perform
    assert_equal 404, curl.response_code
    assert on_missing_called, "Missing handler not called" 
  end

  def test_on_success_with_on_redirect
    curl = Curl::Easy.new(TestServlet.url + '/redirect')
    on_redirect_called = false
    curl.on_success {|c| } # make sure we get the redirect call even though this handler is defined
    curl.on_redirect {|c,code| on_redirect_called = true }
    curl.perform
    assert_equal 302, curl.response_code
    assert on_redirect_called, "Redirect handler not called" 
  end
  
  def test_get_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.http_get
    assert_equal 'GET', curl.body_str
  end
  
  def test_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.http_post([Curl::PostField.content('document_id', 5)])
    assert_equal "POST\ndocument_id=5", curl.unescape(curl.body_str)

    curl.http_put([Curl::PostField.content('document_id', 5)])
    assert_equal "PUT\ndocument_id=5", curl.unescape(curl.body_str)

    curl.http_patch([Curl::PostField.content('document_id', 5)])
    assert_equal "PATCH\ndocument_id=5", curl.unescape(curl.body_str)
  end

  def test_remote_is_easy_handle
    # see: http://pastie.org/560852 and
    # http://groups.google.com/group/curb---ruby-libcurl-bindings/browse_thread/thread/216bb2d9b037f347?hl=en
    [:post, :patch, :put, :get, :head, :delete].each do |method|
      retries = 0
      begin
        count = 0
        m = "http_#{method}".to_sym
        Curl::Easy.send(m, TestServlet.url) do|c|
          count += 1
          assert_equal Curl::Easy, c.class
        end
        assert_equal 1, count, "For request method: #{method.to_s.upcase}"
      rescue Curl::Err::HostResolutionError => e # travis-ci.org fails to resolve... try again?
        retries+=1
        retry if retries < 3
        raise e
      rescue ArgumentError => e
        assert false, "#{m} - #{e.message}"
      end
    end
  end

  # see: https://github.com/rvanlieshout/curb/commit/8bcdefddc0162484681ebd1a92d52a642666a445
  def test_multipart_array_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.multipart_form_post = true
    fields = [
      Curl::PostField.file('foo', File.expand_path(File.join(File.dirname(__FILE__),'..','README.md'))),
      Curl::PostField.file('bar', File.expand_path(File.join(File.dirname(__FILE__),'..','README.md')))
    ]
    curl.http_post(fields)
    assert_match(/HTTP POST file upload/, curl.body_str)
    assert_match(/Content-Disposition: form-data/, curl.body_str)

    curl = Curl::Easy.new(TestServlet.url)
    curl.multipart_form_post = true
    fields = [
      Curl::PostField.file('foo', File.expand_path(File.join(File.dirname(__FILE__),'..','README.md'))),
      Curl::PostField.file('bar', File.expand_path(File.join(File.dirname(__FILE__),'..','README.md')))
    ]
    curl.http_put(fields)
    assert_match(/HTTP POST file upload/, curl.body_str)
    assert_match(/Content-Disposition: form-data/, curl.body_str)

    curl.http_patch(fields)
    assert_match(/HTTP POST file upload/, curl.body_str)
    assert_match(/Content-Disposition: form-data/, curl.body_str)
  end
  
  def test_with_body_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.post_body = 'foo=bar&encoded%20string=val'
    
    curl.perform
    
    assert_equal "POST\nfoo=bar&encoded%20string=val", curl.body_str
    assert_equal 'foo=bar&encoded%20string=val', curl.post_body

    curl = Curl::Easy.new(TestServlet.url)
    curl.put_data = 'foo=bar&encoded%20string=val'
    
    curl.perform
    
    assert_equal "PUT\nfoo=bar&encoded%20string=val", curl.body_str
  end

  def test_post_body_from_to_s_keeps_string_buffer_alive
    post_body = Object.new
    def post_body.to_s
      'foo=bar&encoded%20string=val'
    end

    curl = Curl::Easy.new(TestServlet.url)
    curl.post_body = post_body

    assert_equal 'foo=bar&encoded%20string=val', curl.post_body

    GC.start
    GC.compact if GC.respond_to?(:compact)

    curl.perform
    assert_equal "POST\nfoo=bar&encoded%20string=val", curl.body_str
  end

  def test_post_body_preserves_assigned_snapshot_when_original_string_is_mutated
    curl = Curl::Easy.new(TestServlet.url)
    post_body = String.new('alpha=1')
    curl.post_body = post_body

    post_body.replace('beta=2')

    assert_equal 'beta=2', post_body
    assert_equal 'alpha=1', curl.post_body

    curl.perform

    assert_equal "POST\nalpha=1", curl.body_str
    assert_equal 'alpha=1', curl.post_body
  end

  def test_setopt_postfields_keeps_string_buffer_alive
    curl = Curl::Easy.new(TestServlet.url)
    curl.set(Curl::CURLOPT_POSTFIELDS, 'foo=bar&encoded%20string=val')

    assert_equal 'foo=bar&encoded%20string=val', curl.post_body

    GC.start
    GC.compact if GC.respond_to?(:compact)

    curl.perform
    assert_equal "POST\nfoo=bar&encoded%20string=val", curl.body_str
  end

  def test_setopt_postfields_preserves_assigned_snapshot_when_original_string_is_mutated
    curl = Curl::Easy.new(TestServlet.url)
    post_body = String.new('alpha=1')
    curl.set(Curl::CURLOPT_POSTFIELDS, post_body)

    post_body.replace('beta=2')

    assert_equal 'beta=2', post_body
    assert_equal 'alpha=1', curl.post_body

    curl.perform

    assert_equal "POST\nalpha=1", curl.body_str
    assert_equal 'alpha=1', curl.post_body
  end

  def test_cloned_handle_retains_binary_post_body_after_original_is_reset
    original = Curl::Easy.new(TestServlet.url)
    original.post_body = "a\0b"
    copy = original.dup
    original.reset
    copy.post_body.replace("new value")
    GC.compact if GC.respond_to?(:compact)

    copy.perform
    assert_equal "POST\na\0b", copy.body_str
  end

  def test_setopt_postfields_nil_preserves_post_request
    curl = Curl::Easy.new(TestServlet.url)
    curl.set(Curl::CURLOPT_POST, true)
    curl.set(Curl::CURLOPT_POSTFIELDS, nil)

    curl.perform

    assert_nil curl.post_body
    assert_equal "POST\n", curl.body_str
  end

  def test_form_body_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.http_post('foo=bar', 'encoded%20string=val')
    
    assert_equal "POST\nfoo=bar&encoded%20string=val", curl.body_str
    assert_equal 'foo=bar&encoded%20string=val', curl.post_body

    curl = Curl::Easy.new(TestServlet.url)
    curl.http_put('foo=bar', 'encoded%20string=val')
    
    assert_equal "PUT\nfoo=bar&encoded%20string=val", curl.body_str

    curl = Curl::Easy.new(TestServlet.url)
    curl.http_patch('foo=bar', 'encoded%20string=val')
    
    assert_equal "PATCH\nfoo=bar&encoded%20string=val", curl.body_str
  end

  def test_multipart_file_remote
    [:put, :post, :patch].each {|method|
      curl = Curl::Easy.new(TestServlet.url)
      curl.multipart_form_post = true
      pf = Curl::PostField.file('readme', File.expand_path(File.join(File.dirname(__FILE__),'..','README.md')))
      curl.send("http_#{method}", pf)
      assert_match(/HTTP POST file upload/, curl.body_str)
      assert_match(/Content-Disposition: form-data/, curl.body_str)
    }
  end

  def test_multipart_form_reuse_clears_previous_form
    curl = Curl::Easy.new(TestServlet.url)
    curl.multipart_form_post = true
    curl.http_post(Curl::PostField.content('document_id', '5'))
    assert_match(/document_id/, curl.body_str)

    curl.multipart_form_post = false
    curl.post_body = 'foo=bar'
    curl.http_post

    assert_equal "POST\nfoo=bar", curl.body_str
  end

  def test_multipart_patch_build_failure_restores_easy_request_state
    curl = Curl::Easy.new(TestServlet.url)
    curl.multipart_form_post = true
    field = Curl::PostField.content('document_id', '5')

    field.name = nil
    error = assert_raise(Curl::Err::InvalidPostFieldError) do
      # The first field allocates native multipart form state before the second field raises.
      curl.http_patch(Curl::PostField.content('keep', 'allocated'), field)
    end
    assert_match(/Cannot post unnamed field/, error.message)

    curl.multipart_form_post = false
    curl.perform

    assert_equal 'GET', curl.body_str
  end

  def test_delete_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.http_delete
    assert_equal 'DELETE', curl.body_str
  end

  def test_arbitrary_http_verb
    curl = Curl::Easy.new(TestServlet.url)
    curl.http('PURGE')
    assert_equal 'PURGE', curl.body_str
  end

  def test_head_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.http_head

    redirect = curl.header_str.match(/Location: (.*)/)

    assert_equal '', curl.body_str
    assert_match('/nonexistent', redirect[1])
  end

  def test_head_accessor
    curl = Curl::Easy.new(TestServlet.url)
    curl.head = true
    curl.perform

    redirect = curl.header_str.match(/Location: (.*)/)

    assert_equal '', curl.body_str
    assert_match('/nonexistent', redirect[1])
    curl.head = false
    curl.perform
    assert_equal 'GET', curl.body_str
  end

  def test_put_remote
    curl = Curl::Easy.new(TestServlet.url)
    curl.headers['Content-Type'] = 'application/json'
    assert curl.http_put("message")
    assert_match(/^PUT/, curl.body_str)
    assert_match(/message$/, curl.body_str)
    assert_match(/message$/, curl.body)
    assert_match(/application\/json/, curl.header_str)
    assert_match(/application\/json/, curl.head)
  end 
  
  def test_put_data
    curl = Curl::Easy.new(TestServlet.url)
    curl.put_data = 'message'
    
    curl.perform
    
    assert_match(/^PUT/, curl.body_str)
    assert_match(/message$/, curl.body_str)
  end

  def test_put_data_from_to_s_object
    curl = Curl::Easy.new(TestServlet.url)
    curl.put_data = :message

    curl.perform

    assert_equal "PUT\nmessage", curl.body_str
  end

  def test_put_data_read_exception_sets_result_and_releases_callback_state
    error_class = Class.new(StandardError)
    reader_class = Class.new do
      define_method(:read) do |_len|
        raise error_class, 'upload read failed'
      end

      def seek(_offset, _whence = SEEK_SET)
        0
      end

      def stat
        Struct.new(:size).new(1)
      end
    end

    curl = Curl::Easy.new(TestServlet.url)
    curl.put_data = reader_class.new

    error = assert_raise(error_class) { curl.perform }
    assert_equal 'upload read failed', error.message
    assert_not_equal 0, curl.last_result

    curl.url = TestServlet.url
    curl.http_get

    assert_equal 'GET', curl.body_str
  end

  # https://github.com/taf2/curb/issues/101
  def test_put_data_null_bytes
    curl = Curl::Easy.new(TestServlet.url)
    curl.put_data = "a\0b"
 
    curl.perform
    
    assert_match(/^PUT/, curl.body_str)
    assert_match("a\0b", curl.body_str)
  end

  def test_put_nil_data_no_crash
    curl = Curl::Easy.new(TestServlet.url)
    curl.put_data = nil
    
    curl.perform
  end

  def test_put_remote_file
    curl = Curl::Easy.new(TestServlet.url)
    File.open(__FILE__,'rb') do|f|
      assert curl.http_put(f)
    end
    assert_equal "PUT\n#{File.read(__FILE__)}", curl.body_str.tr("\r", '')
  end
  
  def test_put_class_method
    count = 0
    curl = Curl::Easy.http_put(TestServlet.url,File.open(__FILE__,'rb')) do|c|
      count += 1
      assert_equal Curl::Easy, c.class
    end
    assert_equal 1, count
    assert_equal "PUT\n#{File.read(__FILE__)}", curl.body_str.tr("\r", '')
  end

  # Generate a self-signed cert with
  # openssl req -new -newkey rsa:1024 -days 365 -nodes -x509 \
  #   -keyout tests/cert.pem  -out tests/cert.pem
  def test_cert
    curl = Curl::Easy.new(TestServlet.url)
    curl.cert= File.join(File.dirname(__FILE__),"cert.pem")
    assert_match(/cert.pem$/,curl.cert)
  end

  def test_cert_with_password
    curl = Curl::Easy.new(TestServlet.url)
    path = File.join(File.dirname(__FILE__),"cert.pem")
    curl.certpassword = 'password'
    curl.cert = path
    assert_match(/cert.pem$/,curl.cert)
  end

  def test_cert_type
    curl = Curl::Easy.new(TestServlet.url)
    curl.certtype= "DER"
    assert_equal "DER", curl.certtype
  end

  def test_default_certtype
    curl = Curl::Easy.new(TestServlet.url)
    assert_nil curl.certtype
    curl.certtype = "PEM"
    assert_equal "PEM", curl.certtype
  end

  # Generate a CA cert with instructions at
  # http://technocage.com/~caskey/openssl/
  def test_ca_cert
    curl = Curl::Easy.new(TestServlet.url)
    curl.cacert= File.join(File.dirname(__FILE__),"cacert.pem")
    assert_match(/cacert.pem$/, curl.cacert)
  end

  def test_user_agent
    curl = Curl::Easy.new(TestServlet.url)
    curl.useragent= "Curb-Easy/Ruby"
    assert_equal "Curb-Easy/Ruby",curl.useragent
  end

  def test_username_applied_before_password_coercion
    omit('requires separate username and password options') unless Curl.const_defined?(:CURLOPT_USERNAME)
    username = +'alice'
    password = Object.new
    password.define_singleton_method(:to_str) do
      username.replace('other')
      'pass'
    end
    easy = Curl::Easy.new(TestServlet.url)
    easy.http_auth_types = :basic
    easy.username = username
    easy.password = password
    easy.perform
    assert_equal "Basic #{['alice:pass'].pack('m0')}", $auth_header
  end

  def test_username_password
    curl = Curl::Easy.new(TestServlet.url)
    curl.username = "foo"
    curl.password = "bar"
    if !curl.username.nil?
      assert_equal "foo", curl.username
      assert_equal "bar", curl.password
    else
      curl.userpwd = "foo:bar"
    end
    curl.http_auth_types = :basic
    #curl.verbose = true
    curl.perform
    assert_equal 'Basic Zm9vOmJhcg==', $auth_header
    $auth_header = nil
    # curl checks the auth type supported by the server, so we have to create a 
    # new easy handle if we're going to change the auth type...
    if WINDOWS
      # On Windows, libcurl often uses SSPI for NTLM which yields a different
      # header value and encoding; skip the NTLM-specific assertion.
      return
    end
    # curl 8.20.0 disables NTLM by default and plans to remove it in
    # September 2026; libcurl silently downgrades to Basic when NTLM is
    # unavailable, so skip the NTLM-specific assertion in that case.
    return unless Curl.ntlm?
    curl = Curl::Easy.new(TestServlet.url)
    curl.username = "foo"
    curl.password = "bar"
    if curl.username.nil?
      curl.userpwd = "foo:bar"
    end
    curl.http_auth_types = :ntlm
    curl.perform
    assert_equal 'NTLM TlRMTVNTUAABAAAABoIIAAAAAAAAAAAAAAAAAAAAAAA=', $auth_header
  end

  def test_primary_ip
    curl = Curl::Easy.new(TestServlet.url)
    if curl.respond_to?(:primary_ip)
      curl.perform
      assert_equal '127.0.0.1', curl.primary_ip
    end
  end

  def test_post_streaming
    readme = File.expand_path(File.join(File.dirname(__FILE__),'..','README.md'))
    
    pf = Curl::PostField.file("filename", readme)

    easy = Curl::Easy.new

    easy.url = TestServlet.url
    easy.multipart_form_post = true
    easy.http_post(pf)

    assert_not_equal(0,easy.body.size)
    assert_equal(Digest::MD5.hexdigest(easy.body), Digest::MD5.hexdigest(File.binread(readme)))
  end

  def test_easy_close
    easy = Curl::Easy.new
    easy.close
    easy.url = TestServlet.url
    easy.http_get
  end

  def test_easy_close_restores_error_buffer
    easy = Curl::Easy.new('http://127.0.0.1:1')
    assert_raise(Curl::Err::ConnectionFailedError) { easy.perform }
    assert_not_nil easy.last_error

    easy.close
    easy.url = 'http://127.0.0.1:1'
    assert_raise(Curl::Err::ConnectionFailedError) { easy.perform }

    assert_not_nil easy.last_error
  end

  def test_easy_reset
    easy = Curl::Easy.new
    easy.url = TestServlet.url + "?query=foo"
    easy.max_body_bytes = 1024
    easy.http_get
    settings = easy.reset
    assert_equal 1024, settings[:max_body_bytes]
    assert_nil easy.max_body_bytes
    assert_false easy.reset.key?(:max_body_bytes)
    assert settings.key?(:url)
    assert settings.key?(:body_data)
    assert settings.key?(:header_data)
    easy.url = TestServlet.url
    easy.http_get
  end

  def test_easy_reset_clears_network_policy_allowlists
    easy = Curl::Easy.new(TestServlet.url)
    easy.allowed_hosts = ['127.0.0.1']
    easy.network_policy = :public
    easy.allowed_cidrs = ['1.1.1.0/24']

    settings = easy.reset

    assert settings.key?(:allowed_hosts)
    assert settings.key?(:allowed_cidrs)
    assert_nil easy.allowed_hosts
    assert_nil easy.allowed_cidrs
    assert_equal :none, easy.network_policy
  rescue NotImplementedError
    omit('network_policy=:public requires CURLOPT_OPENSOCKETFUNCTION support')
  end

  def test_frozen_easy_close_and_reset_skip_safety_override_cleanup
    closed_easy = Curl::Easy.new
    closed_easy.freeze

    assert_nothing_raised { closed_easy.close }

    reset_easy = Curl::Easy.new
    reset_easy.safe_http!
    reset_easy.freeze

    assert_nothing_raised { reset_easy.reset }
  end

  def test_last_result_initialization
    # Test for issue #463 - ensure last_result is properly initialized to 0
    easy = Curl::Easy.new
    assert_equal 0, easy.last_result, "last_result should be initialized to 0 for new instance"
    
    # Test that reset also sets last_result to 0
    easy.url = TestServlet.url
    easy.http_get
    easy.reset
    assert_equal 0, easy.last_result, "last_result should be reset to 0 after calling reset"
  end

  def test_easy_use_http_versions
    easy = Curl::Easy.new
    easy.url = TestServlet.url + "?query=foo"
    #puts "http none: #{Curl::HTTP_NONE.inspect}"
    #puts "http1.0: #{Curl::HTTP_1_0.inspect}"
    #puts "http1.1: #{Curl::HTTP_1_1.inspect}"
    easy.version = Curl::HTTP_1_1
    #easy.verbose = true
    easy.http_get
  end

  def test_easy_http_verbs
    curl = Curl::Easy.new(TestServlet.url)
    curl.http_delete
    assert_equal 'DELETE', curl.body_str
    curl.http_get
    assert_equal 'GET', curl.body_str
    curl.http_post
    assert_equal "POST\n", curl.body_str
    curl.http('PURGE')
    assert_equal 'PURGE', curl.body_str
    curl.http_put('hello')
    assert_equal "PUT\nhello", curl.body_str
    curl.http('COPY')
    assert_equal 'COPY', curl.body_str

    curl.http_patch
    assert_equal "PATCH\n", curl.body_str

    curl.http_put
    assert_equal "PUT\n", curl.body_str
  end

  def test_easy_http_verbs_must_respond_to_str
    # issue http://github.com/taf2/curb/issues/45
    assert_nothing_raised do
      c = Curl::Easy.new ; c.url = TestServlet.url ; c.http(:get)
    end

    assert_raise RuntimeError do
      c = Curl::Easy.new ; c.url = TestServlet.url ; c.http(FooNoToS.new)
    end

  end

  # http://github.com/taf2/curb/issues/#issue/33
  def test_easy_http_verbs_with_errors
    curl = Curl::Easy.new("http://127.0.0.1:9012/") # test will fail if http server on port 9012
    assert_raise Curl::Err::ConnectionFailedError do
      curl.http_delete
    end
    curl.url = TestServlet.url
    curl.http_get
    assert_equal 'GET', curl.body_str
  end

  def test_easy_can_put_with_content_length
    curl = Curl::Easy.new(TestServlet.url)
    rd, wr = IO.pipe
    buf = (("hello")* (1000 / 5))

    producer = Thread.new do
      5.times do
        wr << buf
        sleep 0.1 # act as a slow producer
      end
    end

    consumer = Thread.new do

      #curl.verbose = true
      curl.headers['Content-Length'] = buf.size * 5
      curl.headers['User-Agent']     = "Something else"
      curl.headers['Content-Type']   = "text/javascript"
      curl.headers['Date']           = Time.now.httpdate
      curl.headers['Host']           = 's3.amazonaws.com'
      curl.headers['Accept']         = '*/*'
      curl.headers['Authorization']  = 'Foo Bar Biz Baz'
      curl.http_put(rd)
      assert_match(/^PUT/, curl.body_str)
      assert_match(/hello$/, curl.body_str)
      curl.header_str
      curl.body_str
    end

    producer.join
    wr.close
    consumer.join

  end

  def test_get_set_multi_on_easy
    easy = Curl::Easy.new
    assert_nil easy.multi
    multi = Curl::Multi.new
    easy.multi = multi
    assert_not_nil easy.multi
    assert_equal multi, easy.multi
  end

  def test_raise_on_progress
    c = Curl::Easy.new($TEST_URL)
    c.on_progress {|w,x,y,z| raise "error" }
    c.perform
  rescue => e
    assert_equal 'Curl::Err::AbortedByCallbackError', e.class.to_s
    c.close
  end

  def test_raise_on_success
    c = Curl::Easy.new($TEST_URL)
    c.on_success {|x| raise "error" }
    c.perform
  rescue Curl::Err::AbortedByCallbackError => e
    assert_equal 'Curl::Err::AbortedByCallbackError', e.class.to_s
    c.close
  end

  def test_raise_on_debug
    c = Curl::Easy.new($TEST_URL)
    c.on_debug { raise "error" }
    c.perform
    assert true, "raise in on debug has no effect"
  end

  def test_status_codes
    curl = Curl::Easy.new(TestServlet.url)
    curl.perform
    assert_equal '200 OK', curl.status
  end

  def test_close_in_on_callbacks
    curl = Curl::Easy.new(TestServlet.url)
    curl.on_body {|d| curl.close; d.size }
    assert_raises RuntimeError do
      curl.perform
    end
  end

  def test_close_during_http_post_argument_coercion_is_blocked
    curl = Curl::Easy.new(TestServlet.url)
    field = Object.new
    field.define_singleton_method(:to_s) do
      curl.close
      "a=b"
    end

    error = assert_raise(RuntimeError) { curl.http_post(field) }
    assert_match(/Cannot close an active curl handle/, error.message)

    assert_nothing_raised { curl.close }
  end

  def test_close_during_url_coercion_is_blocked
    curl = Curl::Easy.new
    url = Object.new
    url.define_singleton_method(:to_str) do
      curl.close
      TestServlet.url
    end

    curl.url = url
    error = assert_raise(RuntimeError) { curl.perform }
    assert_match(/Cannot close an active curl handle/, error.message)

    assert_nothing_raised { curl.close }
  end

  def test_close_in_on_progress_is_blocked
    curl = Curl::Easy.new(TestServlet.url)
    did_raise = false

    curl.on_progress do |_dltotal, _dlnow, _ultotal, _ulnow|
      unless did_raise
        begin
          curl.close
        rescue RuntimeError
          did_raise = true
        end
      end
      true
    end

    curl.perform
    assert did_raise
  end

  def test_close_in_on_debug_is_blocked
    curl = Curl::Easy.new(TestServlet.url)
    did_raise = false

    curl.on_debug do |_type, _data|
      unless did_raise
        begin
          curl.close
        rescue RuntimeError
          did_raise = true
        end
      end
    end

    curl.perform
    assert did_raise
  end

  def test_close_in_upload_read_is_blocked
    curl = Curl::Easy.new(TestServlet.url)

    reader_class = Class.new do
      attr_reader :close_blocked

      def initialize(curl)
        @curl = curl
        @done = false
        @close_blocked = false
      end

      def read(_len)
        return nil if @done

        @done = true
        begin
          @curl.close
        rescue RuntimeError
          @close_blocked = true
        end

        'hello'
      end

      def seek(_offset, _whence = SEEK_SET)
        0
      end

      def stat
        Struct.new(:size).new(5)
      end
    end

    reader = reader_class.new(curl)
    curl.http_put(reader)

    assert reader.close_blocked
    assert_equal "PUT\nhello", curl.body_str
  end

  def test_set_unsupported_options
    curl = Curl::Easy.new
    assert_raises TypeError do
      curl.set(99999, 1)
    end
  end

  def test_poison
    res_a = Curl.get("#{TestServlet.url}?a_body")
    first_a_body = Digest::MD5.hexdigest(res_a.body)
    res_b = Curl.get("#{TestServlet.url}?b_body")

    b_body = Digest::MD5.hexdigest(res_b.body)
    a_body = Digest::MD5.hexdigest(res_a.body)
    assert_not_equal a_body, b_body, "we expected #{a_body} to be #{first_a_body}"
  end

  include TestServerMethods 

  def setup
    server_setup
  end

  # Replacing request state while libcurl is still sending the old state
  # freed buffers libcurl was reading (use-after-free). Every entry point that
  # hands libcurl new request state must refuse while the handle is active.
  ACTIVE_HANDLE_MUTATORS = {
    'post_body=' => ->(easy) { easy.post_body = 'replacement' },
    'put_data=' => ->(easy) { easy.put_data = 'replacement' },
    'autoreferer=' => ->(easy) { easy.autoreferer = true },
    'http_post' => ->(easy) { easy.http_post('replacement') },
    'http_put' => ->(easy) { easy.http_put('replacement') },
    'http_patch' => ->(easy) { easy.http_patch('replacement') },
    'http_delete' => ->(easy) { easy.http_delete },
    'http(:OPTIONS)' => ->(easy) { easy.http(:OPTIONS) },
    '__curb_native_setup!' => ->(easy) { easy.__send__(:__curb_native_setup!) },
  }.freeze

  def test_request_state_cannot_be_replaced_during_own_transfer
    ACTIVE_HANDLE_MUTATORS.each do |name, mutate|
      easy = Curl::Easy.new(TestServlet.url)
      easy.post_body = 'original'
      errors = []
      easy.on_body do |data|
        begin
          mutate.call(easy)
        rescue RuntimeError => e
          errors << e
        end
        data.bytesize
      end

      easy.perform

      assert_equal 1, errors.length, name
      assert_match(/Cannot modify an active curl handle/, errors.first.message, name)
      assert_equal 200, easy.response_code, name
      assert_equal 'original', easy.post_body, name

      # Once idle, the same mutation is allowed again.
      easy.on_body
      assert_nothing_raised(name) { mutate.call(easy) }
    end
  end

  def test_request_state_cannot_be_replaced_on_active_sibling_transfer
    ACTIVE_HANDLE_MUTATORS.each do |name, mutate|
      # The sibling's response is delayed so it is still in flight when the
      # first transfer's body callback runs.
      server = CurbTinyHTTPServer.new
      multi = Curl::Multi.new
      first = Curl::Easy.new(TestServlet.url)
      sibling = Curl::Easy.new(server.url('/delay/0.3'))
      sibling.post_body = 'original'
      errors = []
      first.on_body do |data|
        begin
          mutate.call(sibling)
        rescue RuntimeError => e
          errors << e
        end
        data.bytesize
      end

      multi.add(first)
      multi.add(sibling)
      multi.perform

      assert_operator errors.length, :>=, 1, name
      errors.each { |e| assert_match(/Cannot modify an active curl handle/, e.message, name) }
      assert_equal 200, sibling.response_code, name
      assert_equal 'delayed', sibling.body_str, name
      assert_equal 'original', sibling.post_body, name
    ensure
      multi.close if multi
      server.close if server
    end
  end

  def test_native_response_buffers_lazy_materialization_and_clone
    easy = Curl::Easy.new(TestServlet.url)
    easy.perform

    # Clone before body_str/header_str are materialized to verify native buffers copy cleanly.
    cloned = easy.clone
    assert_equal 'GET', cloned.body_str
    assert_match(/HTTP\/1\./, cloned.header_str)

    # Repeated reads return the same cached Ruby String instance and preserve mutations.
    first_body = easy.body_str
    first_header = easy.header_str
    assert_equal 'GET', first_body
    first_body << '!'
    assert_same first_body, easy.body_str
    assert_equal 'GET!', easy.body_str
    assert_same first_header, easy.header_str

    # Subsequent perform resets buffers cleanly.
    easy.perform
    assert_equal 'GET', easy.body_str
  ensure
    cloned.close if defined?(cloned) && cloned
    easy.close if defined?(easy) && easy
  end

  def test_native_response_buffers_mid_transfer_read_in_progress_callback
    easy = Curl::Easy.new(TestServlet.url)
    snapshots = []
    easy.on_progress do |_dltotal, _dlnow, _ultotal, _ulnow|
      snapshots << easy.body_str
      true
    end

    easy.perform

    assert_equal 'GET', easy.body_str
    assert snapshots.all? { |s| s.is_a?(String) }
  ensure
    easy.close if defined?(easy) && easy
  end

  def test_native_response_buffers_concurrent_threads_without_gvl
    threads = 4.times.map do
      Thread.new do
        easy = Curl::Easy.new(TestServlet.url)
        5.times do
          easy.perform
          assert_equal 200, easy.response_code
          assert_equal 'GET', easy.body_str
          assert_match(/HTTP\/1\./, easy.header_str)
        end
        easy.multi.close if easy.multi
        easy.close
      end
    end
    threads.each(&:join)
  end

  def test_large_header_collections_preserve_exact_order_and_cookie_appending
    received_headers = []
    server = TCPServer.new('127.0.0.1', 0)
    port = server.addr[1]
    accept_thread = Thread.new do
      2.times do
        client = server.accept
        raw = +''
        while (line = client.gets)
          raw << line
          break if line == "\r\n"
        end
        received_headers << raw
        client.write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok")
        client.close
      end
    end

    url = "http://127.0.0.1:#{port}/headers"

    # Hash headers (200 headers) + manual cookies
    hash_headers = {}
    200.times { |i| hash_headers["X-Hash-#{format('%03d', i)}"] = "val-#{i}" }
    e1 = Curl::Easy.new(url)
    e1.headers = hash_headers
    e1.cookies = "session=abc"
    e1.perform
    assert_equal 'ok', e1.body_str

    # Array headers (200 headers)
    array_headers = Array.new(200) { |i| "X-Arr-#{format('%03d', i)}: val-#{i}" }
    e2 = Curl::Easy.new(url)
    e2.headers = array_headers
    e2.perform
    assert_equal 'ok', e2.body_str

    accept_thread.join

    hash_lines = received_headers[0].lines.map(&:strip).select { |l| l.start_with?('X-Hash-') }
    assert_equal 200, hash_lines.length
    assert_equal (0...200).map { |i| "X-Hash-#{format('%03d', i)}: val-#{i}" }, hash_lines
    assert_match(/^Cookie: session=abc\r\n/, received_headers[0])

    arr_lines = received_headers[1].lines.map(&:strip).select { |l| l.start_with?('X-Arr-') }
    assert_equal 200, arr_lines.length
    assert_equal array_headers, arr_lines
  ensure
    accept_thread.kill if defined?(accept_thread) && accept_thread&.alive?
    server.close if defined?(server) && server && !server.closed?
    e1.close if defined?(e1) && e1
    e2.close if defined?(e2) && e2
  end

end
