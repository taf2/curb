require File.expand_path(File.join(File.dirname(__FILE__), 'helper'))
require 'openssl'
require 'tempfile'

# Regressions found while reviewing the changes between 1.6.0 and 1.6.1.
#
# Every test here passes on 1.6.0 and fails without the matching fix, except
# test_child_exit_does_not_close_the_parents_tls_connection, which also fails
# on 1.6.0.
#
# Tests that can crash or hang the VM, or that measure the whole process, run
# their client code in a separate Ruby process. A crash is then reported as an
# ordinary failure instead of taking the test run down with it.
class TestCurbCurl161Regressions < Test::Unit::TestCase
  # Keep-alive HTTP server that records which connection served each request.
  #
  # /size/N returns N bytes, and /paused/N does so with a pause after the
  # first few. Any other path returns the number of the connection it arrived
  # on. If a block is given it sees each request first. It can return :drop to
  # close the connection without a response, or :close to respond and then
  # close it.
  class KeepAliveServer
    Request = Struct.new(:path, :body, :connection)

    attr_reader :port

    def initialize(ssl_context: nil, &on_request)
      @ssl_context = ssl_context
      @on_request = on_request
      @mutex = Mutex.new
      @requests = []
      @payload_cache = {}
      @accepted = 0
      @open = 0
      @listener = TCPServer.new('127.0.0.1', 0)
      @port = @listener.addr[1]
      @workers = []
      @acceptor = Thread.new { accept_loop }
    end

    def url(path = '/', host: '127.0.0.1')
      "#{@ssl_context ? 'https' : 'http'}://#{host}:#{@port}#{path}"
    end

    def requests
      @mutex.synchronize { @requests.dup }
    end

    # Connections accepted so far.
    def accepted
      @mutex.synchronize { @accepted }
    end

    # Connections the client has not closed yet.
    def open
      @mutex.synchronize { @open }
    end

    def close
      @listener.close rescue nil
      @acceptor.kill
      @acceptor.join(2)
      @workers.each { |thread| thread.kill; thread.join(2) }
    end

    private

    def accept_loop
      loop do
        socket = @listener.accept
        connection = @mutex.synchronize { @open += 1; @accepted += 1 }
        @workers << Thread.new { serve(socket, connection) }
      end
    rescue IOError, SystemCallError
      nil
    end

    def serve(socket, connection)
      socket.setsockopt(Socket::IPPROTO_TCP, Socket::TCP_NODELAY, 1)
      stream = socket
      if @ssl_context
        stream = OpenSSL::SSL::SSLSocket.new(socket, @ssl_context)
        stream.accept
      end

      while (request_line = stream.gets)
        body = read_body(stream)
        request = Request.new(request_line.split(' ')[1], body, connection)
        @mutex.synchronize { @requests << request }
        action = @on_request && @on_request.call(request)
        break if action == :drop

        size = request.path[%r{\A/(?:size|paused)/(\d+)}, 1]
        payload = if size
                    n = Integer(size)
                    @mutex.synchronize { @payload_cache[n] ||= ('x' * n).freeze }
                  else
                    connection.to_s
                  end
        stream.write("HTTP/1.1 200 OK\r\nContent-Length: #{payload.bytesize}\r\n")
        stream.write("Connection: close\r\n") if action == :close
        stream.write("\r\n")
        if request.path.start_with?('/paused/')
          stream.write(payload.byteslice(0, 4000))
          sleep 0.02
          stream.write(payload.byteslice(4000..-1)) if payload.bytesize > 4000
        else
          stream.write(payload)
        end
        break if action == :close
      end
    rescue IOError, SystemCallError, OpenSSL::SSL::SSLError
      nil
    ensure
      socket.close rescue nil
      @mutex.synchronize { @open -= 1 }
    end

    def read_body(stream)
      length = 0
      chunked = false
      while (line = stream.gets) && line != "\r\n"
        length = Integer($1) if line =~ /\Acontent-length:\s*(\d+)/i
        chunked = true if line =~ /\Atransfer-encoding:\s*chunked/i
      end
      return length.zero? ? '' : stream.read(length) unless chunked

      body = +''
      while (size = stream.gets.to_i(16)) > 0
        body << stream.read(size)
        stream.gets
      end
      stream.gets
      body
    end
  end

  # Shared by the client scripts below.
  CLIENT_PRELUDE = <<-'RUBY'
    $stdout.sync = true
    require 'curb'

    def rss_mb
      if File.readable?('/proc/self/status')
        File.read('/proc/self/status')[/VmRSS:\s+(\d+)/, 1].to_i / 1024.0
      else
        `ps -o rss= -p #{Process.pid}`.to_i / 1024.0
      end
    end

    def now
      Process.clock_gettime(Process::CLOCK_MONOTONIC)
    end
  RUBY

  def setup
    @servers = []
    Curl::Multi.autoclose = false
    reset_implicit_pool
  end

  def teardown
    reset_implicit_pool
    @servers.each(&:close)
  end

  # --- Ruby code called while the GVL is released ---------------------------

  # put_data= installs a read callback that calls the Ruby object's #read. When
  # it is set after Multi#add, the multi still believes no attached easy needs
  # Ruby and calls curl_multi_perform without the GVL.
  def test_put_data_set_after_multi_add_reads_with_the_gvl_held
    omit_if_threads_cannot_overlap
    server = start_server

    assert_client_succeeds(<<-'RUBY', server.url('/upload'))
      class Source
        def initialize
          @reads = 0
        end

        def read(_length)
          (@reads += 1) > 200 ? nil : 'y' * 1000
        end
      end

      # Allocation in other threads keeps the GC busy, so any object that
      # Source#read allocates without the GVL corrupts the heap.
      2.times do
        Thread.new do
          loop { Array.new(200) { 'q' * 60 }; Thread.pass }
        end
      end

      10.times do
        multi = Curl::Multi.new
        easy = Curl::Easy.new(ARGV[0])
        easy.headers['Content-Length'] = '200000'
        multi.add(easy)
        easy.put_data = Source.new
        multi.perform
        multi.close
        abort "upload failed: #{easy.last_result}" unless easy.last_result == 0
      end
    RUBY

    uploads = server.requests.map { |request| request.body.bytesize }
    assert_equal [200_000] * 10, uploads
  end

  # Reading body_str during a transfer switches later chunks to appending to
  # that Ruby String, which must then happen with the GVL held. Otherwise the
  # String is reallocated while other threads are using it.
  def test_body_str_read_in_perform_block_keeps_the_gvl_for_later_chunks
    assert_body_append_holds_the_gvl(<<-'RUBY')
      multi.add(easy)
      multi.perform { $live_body = easy.body_str }
    RUBY
  end

  def test_body_str_read_in_another_easys_callback_keeps_the_gvl_for_later_chunks
    assert_body_append_holds_the_gvl(<<-'RUBY')
      sibling = Curl::Easy.new(ARGV[1])
      sibling.on_complete { $live_body = easy.body_str }
      multi.add(easy)
      multi.add(sibling)
      multi.perform
    RUBY
  end

  # Each time curb releases the GVL beside a CPU-bound thread, it waits up to a
  # 100ms time slice to get it back. 1.6.0 waited at most once per small
  # request.
  def test_small_requests_wait_for_the_gvl_at_most_once
    omit('timing is not meaningful under valgrind') if memcheck?
    omit('needs a 100ms thread time slice') if ENV['RUBY_THREAD_TIMESLICE'] || WINDOWS
    server = start_server

    output = assert_client_succeeds(<<-'RUBY', server.url('/size/2000'))
      easy = Curl::Easy.new(ARGV[0])
      easy.perform
      Thread.new { loop { } }
      sleep 0.1

      requests = waited_twice = 0
      while requests < 18 && waited_twice < 5
        started = now
        easy.perform
        requests += 1
        waited_twice += 1 if now - started > 0.15
      end
      puts "waited_twice=#{waited_twice}/#{requests}"
    RUBY

    waited_twice, requests = output[%r{waited_twice=(\d+/\d+)}, 1].split('/').map(&:to_i)
    assert_operator waited_twice, :<, 5,
                    "#{waited_twice} of #{requests} small GETs waited for the GVL more than once"
  end

  # --- Memory ---------------------------------------------------------------

  # Response bodies live in malloc'd buffers that Ruby cannot see. Unless the
  # GC is told about them, garbage easies with unread bodies pile up.
  def test_garbage_easies_with_unread_bodies_are_collected
    omit_unless_rss_is_measurable
    server = start_server

    output = assert_client_succeeds(<<-'RUBY', server.url('/size/5000000'))
      3.times { Curl.get(ARGV[0]).response_code }
      GC.start
      base = peak = rss_mb
      40.times do
        Curl.get(ARGV[0]).response_code
        peak = [peak, rss_mb].max
      end
      puts "growth_mb=#{(peak - base).round}"
    RUBY

    growth = output[/growth_mb=(-?\d+)/, 1].to_i
    assert_operator growth, :<, 110,
                    "40 discarded 5MB responses grew the process by #{growth}MB"
  end

  # body_str copies the native buffer into a String. Keeping both doubles the
  # cost of every easy the caller holds on to.
  def test_kept_easy_does_not_hold_its_body_twice
    omit_unless_rss_is_measurable
    server = start_server

    output = assert_client_succeeds(<<-'RUBY', server.url('/size/60000'))
      multi = Curl::Multi.new
      fetch = lambda do
        easy = Curl::Easy.new(ARGV[0])
        multi.add(easy)
        multi.perform
        easy.body_str
        easy
      end

      20.times { fetch.call }
      GC.start
      base = rss_mb
      kept = Array.new(400) { fetch.call }
      GC.start
      puts "per_easy_kb=#{((rss_mb - base) * 1024 / kept.length).round}"
    RUBY

    per_easy = output[/per_easy_kb=(-?\d+)/, 1].to_i
    assert_operator per_easy, :<, 90,
                    "each kept easy with a 60KB body uses #{per_easy}KB"
  end

  # --- Name resolution leaking through the shared pool ----------------------

  def test_resolve_does_not_leave_a_connection_for_other_easies
    assert_resolve_stays_private(start_server)
  end

  # With the pinned connection gone, a new one still takes its address from
  # the shared DNS cache.
  def test_resolve_does_not_leave_a_dns_entry_for_other_easies
    assert_resolve_stays_private(start_server { :close })
  end

  # Callers pin addresses to defend against SSRF and DNS rebinding, so a pin
  # must not be skipped because the pool has an open connection to that host.
  def test_resolve_is_honoured_when_the_pool_is_connected_to_that_host
    server = start_server
    url = server.url('/', host: 'localhost')

    plain = Curl::Easy.new(url)
    plain.proxy_url = ''
    plain.perform
    assert_equal 1, server.requests.length

    pinned = Curl::Easy.new(url)
    pinned.proxy_url = ''
    pinned.connect_timeout = 2
    pinned.resolve = ["localhost:#{server.port}:127.0.0.2"] # nothing listens here
    begin
      pinned.perform
    rescue Curl::Err::CurlError
      nil
    end

    assert_equal 1, server.requests.length,
                 'a request pinned to 127.0.0.2 was sent to 127.0.0.1'
  end

  # --- Connection reuse -----------------------------------------------------

  # A POST the server handled but did not answer must raise. On a reused
  # connection libcurl assumes the server had closed it and sends it again.
  def test_one_shot_post_is_not_sent_twice
    server = start_server do |request|
      :drop if request.body == 'charge=2'
    end

    assert_equal 200, Curl.post(server.url, 'charge=1').response_code
    assert_raise(Curl::Err::GotNothingError) { Curl.post(server.url, 'charge=2') }
    assert_equal 1, server.requests.count { |request| request.body == 'charge=2' }
  end

  def test_easy_keeps_its_connection_when_used_from_other_threads
    server = start_server
    easy = Curl::Easy.new(server.url)

    5.times { Thread.new { easy.perform }.join }

    assert_equal 5, server.requests.length
    assert_equal 1, server.accepted
  end

  # Callers rely on easy.multi being available after perform to release the
  # easy's connection explicitly.
  def test_easy_multi_is_available_after_perform
    easy = Curl::Easy.new(start_server.url)
    easy.perform

    assert_kind_of Curl::Multi, easy.multi
    assert_nothing_raised { easy.multi.close }
  end

  # Threads in a server's worker pool are idle most of the time and never
  # exit, so whatever they leave open stays open.
  def test_idle_threads_do_not_keep_connections_open
    servers = Array.new(4) { start_server }
    finished = Queue.new
    release = Queue.new
    # Overwrite stale C stack frames left below the thread's vm_exec_core frame
    # so MRI's conservative stack scan (notably on Ruby 3.0/3.1) does not pin
    # the last Curl::Easy returned by Curl.get while the thread sleeps in pop.
    scrub_c_stack = lambda do |depth|
      1.times { scrub_c_stack.call(depth - 1) } if depth > 0
      nil
    end
    threads = Array.new(10) do
      Thread.new do
        servers.each { |server| Curl.get(server.url); nil }
        scrub_c_stack.call(8)
        finished << true
        release.pop
      end
    end
    threads.length.times { finished.pop }

    still_open = nil
    20.times do
      GC.start
      still_open = servers.sum(&:open)
      break if still_open < threads.length
      sleep 0.05
    end

    assert_operator still_open, :<, threads.length,
                    "#{threads.length} idle threads hold #{still_open} connections open"
  ensure
    threads.length.times { release << true } if threads
    threads.each(&:join) if threads
  end

  # Not new in 1.6.1: this fails on 1.6.0 too. When the child exits, freeing
  # its copy of the multi sends a TLS close on the socket it shares with the
  # parent.
  def test_child_exit_does_not_close_the_parents_tls_connection
    omit('Process.fork is unavailable') if NO_FORK
    server = start_server(ssl_context: self_signed_context)

    output = assert_client_succeeds(<<-'RUBY', server.url)
      multi = Curl::Multi.new
      fetch = lambda do
        easy = Curl::Easy.new(ARGV[0])
        easy.ssl_verify_peer = false
        easy.ssl_verify_host = 0
        multi.add(easy)
        multi.perform
        easy.body_str
      end

      before = fetch.call
      Process.wait(fork { exit })
      sleep 0.05
      puts "connections=#{before},#{fetch.call}"
    RUBY

    assert_equal '1,1', output[/connections=(\S+)/, 1],
                 'the parent had to reconnect after its child exited'
  end

  # Adding an easy to a multi before fork and calling perform in the child must
  # send the queued request cleanly (both on a fresh multi and on a multi that
  # already holds a parent TLS connection), without closing the parent's socket.
  def test_child_performs_easy_added_before_fork
    omit('Process.fork is unavailable') if NO_FORK
    server = start_server(ssl_context: self_signed_context)

    output = assert_client_succeeds(<<-'RUBY', server.url)
      # 1. Fresh multi (never performed before fork)
      fresh_multi = Curl::Multi.new
      fresh_easy = Curl::Easy.new(ARGV[0])
      fresh_easy.ssl_verify_peer = false
      fresh_easy.ssl_verify_host = 0
      completed = false
      fresh_easy.on_complete { completed = true }
      fresh_multi.add(fresh_easy)

      rd, wr = IO.pipe
      pid = fork do
        rd.close
        fresh_multi.perform
        wr.write("fresh=#{fresh_easy.body_str}:#{completed}")
        wr.close
        exit
      end
      wr.close
      fresh_out = rd.read
      rd.close
      _, st = Process.wait2(pid)
      abort "fresh child failed: #{st}" unless st.success?
      fresh_multi.perform
      abort "fresh parent failed: #{fresh_easy.body_str.inspect}" if fresh_easy.body_str.empty?

      # 2. Multi that already performed a TLS request before adding + forking
      tls_multi = Curl::Multi.new
      first = Curl::Easy.new(ARGV[0])
      first.ssl_verify_peer = false
      first.ssl_verify_host = 0
      tls_multi.add(first)
      tls_multi.perform
      before = first.body_str

      queued = Curl::Easy.new(ARGV[0])
      queued.ssl_verify_peer = false
      queued.ssl_verify_host = 0
      queued_completed = false
      queued.on_complete { queued_completed = true }
      tls_multi.add(queued)

      rd, wr = IO.pipe
      pid = fork do
        rd.close
        tls_multi.perform
        wr.write("tls_child=#{queued.body_str}:#{queued_completed}")
        wr.close
        exit
      end
      wr.close
      tls_child_out = rd.read
      rd.close
      _, st = Process.wait2(pid)
      abort "tls child failed: #{st}" unless st.success?

      sleep 0.03
      tls_multi.perform
      after = queued.body_str

      puts "#{fresh_out} #{tls_child_out} parent=#{before},#{after}"
    RUBY

    assert_match(/fresh=\d+:true/, output)
    assert_match(/tls_child=\d+:true/, output)
    parent_conns = output.match(/parent=(\d+),(\d+)/)&.captures
    assert_not_nil parent_conns, "missing parent connections in output: #{output}"
    assert_equal parent_conns[0], parent_conns[1],
                 "parent lost its TLS connection after child performed queued easy: #{output}"
  end

  # Removing an inherited attached easy, closing its inherited multi, or letting
  # the inherited multi be collected in the child must not leave libcurl
  # thinking the easy is still attached (MultiAddedAlready) and must not disturb
  # the parent's TLS connection.
  def test_child_can_reuse_easy_after_remove_close_or_gc_across_fork
    omit('Process.fork is unavailable') if NO_FORK
    server = start_server(ssl_context: self_signed_context)

    output = assert_client_succeeds(<<-'RUBY', server.url)
      multi = Curl::Multi.new
      warm = Curl::Easy.new(ARGV[0])
      warm.ssl_verify_peer = false
      warm.ssl_verify_host = 0
      multi.add(warm)
      multi.perform
      before = warm.body_str

      easy = Curl::Easy.new(ARGV[0])
      easy.ssl_verify_peer = false
      easy.ssl_verify_host = 0
      multi.add(easy)

      run_child = lambda do |label, &blk|
        rd, wr = IO.pipe
        pid = fork do
          rd.close
          blk.call
          wr.write("#{label}=#{easy.body_str}")
          wr.close
          exit
        end
        wr.close
        res = rd.read
        rd.close
        _, st = Process.wait2(pid)
        abort "#{label} child failed: #{st}" unless st.success?
        res
      end

      r1 = run_child.call('remove') { multi.remove(easy); easy.perform }
      r2 = run_child.call('close')  { multi.close; easy.perform }
      r3 = run_child.call('raw_close') { multi._close; easy.perform }
      r4 = run_child.call('reset') do
        easy.reset
        easy.url = ARGV[0]
        easy.ssl_verify_peer = false
        easy.ssl_verify_host = 0
        easy.perform
      end

      sleep 0.03
      multi.perform
      after = easy.body_str
      puts "#{r1} #{r2} #{r3} #{r4} parent=#{before},#{after}"
    RUBY

    assert_match(/remove=\d+/, output)
    assert_match(/close=\d+/, output)
    assert_match(/raw_close=\d+/, output)
    assert_match(/reset=\d+/, output)
    parent_conns = output.match(/parent=(\d+),(\d+)/)&.captures
    assert_not_nil parent_conns, "missing parent connections in output: #{output}"
    assert_equal parent_conns[0], parent_conns[1],
                 "parent lost its TLS connection after child reused easy: #{output}"
  end

  # In a long-lived prefork worker, closing an inherited multi must release the
  # child's copy of the inherited TCP/TLS connection descriptor without calling
  # curl_multi_cleanup() (which deadlocks libcurl 8.x's resolver thread pool
  # and sends TLS close_notify on the parent's live connection).
  def test_child_releases_inherited_socket_descriptors_after_close
    omit('Process.fork is unavailable') if NO_FORK
    server = start_server(ssl_context: self_signed_context)

    output = assert_client_succeeds(<<-'RUBY', server.url)
      def open_socket_inodes
        return nil unless File.directory?('/proc/self/fd')
        Dir.children('/proc/self/fd').map do |fd|
          target = File.readlink("/proc/self/fd/#{fd}")
          target if target.start_with?('socket:[')
        rescue Errno::ENOENT, Errno::EACCES
          nil
        end.compact
      end

      multi = Curl::Multi.new
      fetch = lambda do
        easy = Curl::Easy.new(ARGV[0])
        easy.ssl_verify_peer = false
        easy.ssl_verify_host = 0
        multi.add(easy)
        multi.perform
        body = easy.body_str
        easy.close
        body
      end

      # Snapshot sockets after multi.new (excludes libcurl's internal wakeup
      # socketpair on the abandoned CURLM*) so conn_inodes tracks the TLS socket.
      before_fetch_inodes = open_socket_inodes
      before = fetch.call
      conn_inodes = before_fetch_inodes ? (open_socket_inodes - before_fetch_inodes) : []

      child_ready_r, child_ready_w = IO.pipe
      parent_done_r, parent_done_w = IO.pipe

      pid = fork do
        child_ready_r.close
        parent_done_w.close

        multi.close
        GC.start
        child_inodes = open_socket_inodes
        retained = child_inodes ? (child_inodes & conn_inodes).length : 0
        child_ready_w.write("retained=#{retained}\n")
        child_ready_w.close

        # Stay alive until parent verifies its connection is still healthy.
        parent_done_r.read
        parent_done_r.close
        exit
      end

      child_ready_w.close
      parent_done_r.close
      child_info = child_ready_r.read
      child_ready_r.close

      # Parent's TLS connection must still be alive and reusable after child closed.
      after = fetch.call
      multi.close

      puts "conn_sockets=#{conn_inodes.length} #{child_info.strip} connections=#{before},#{after}"
      parent_done_w.write("done")
      parent_done_w.close
      _, st = Process.wait2(pid)
      abort "child failed: #{st}" unless st.success?
    RUBY

    assert_equal '1,1', output[/connections=(\S+)/, 1],
                 "parent lost its TLS connection after child closed multi: #{output}"
    if File.directory?('/proc/self/fd')
      conn_sockets = output[/conn_sockets=(\d+)/, 1].to_i
      retained = output[/retained=(\d+)/, 1].to_i
      assert_operator conn_sockets, :>=, 1,
                      "expected parent multi to hold at least one TLS socket: #{output}"
      assert_equal 0, retained,
                   "child retained #{retained} inherited TLS socket inode(s) after close: #{output}"
    end
  end

  # If the child lowers RLIMIT_NOFILE below an inherited socket descriptor
  # (while still leaving room to open /dev/null), dup2() fails with EBADF. The
  # child must fall back to closing the inherited socket and abandoning the
  # handle instead of running curl_multi_cleanup() on the parent's TLS socket.
  def test_child_dup2_failure_does_not_close_the_parents_tls_connection
    omit('Process.fork is unavailable') if NO_FORK
    omit('RLIMIT_NOFILE is unavailable') unless Process.const_defined?(:RLIMIT_NOFILE)
    server = start_server(ssl_context: self_signed_context)

    output = assert_client_succeeds(<<-'RUBY', server.url)
      def open_socket_map
        return {} unless File.directory?('/proc/self/fd')
        Dir.children('/proc/self/fd').each_with_object({}) do |fd, map|
          target = File.readlink("/proc/self/fd/#{fd}")
          map[fd.to_i] = target if target.start_with?('socket:[')
        rescue Errno::ENOENT, Errno::EACCES
          nil
        end
      end

      multi = Curl::Multi.new
      fetch = lambda do
        easy = Curl::Easy.new(ARGV[0])
        easy.ssl_verify_peer = false
        easy.ssl_verify_host = 0
        multi.add(easy)
        multi.perform
        body = easy.body_str
        easy.close
        body
      end

      # Push the TLS socket onto a higher descriptor number, then free the low
      # slots so open("/dev/null") succeeds in the child while dup2() onto the
      # high socket fd fails with EBADF once RLIMIT_NOFILE is lowered.
      spacers = Array.new(32) { File.open('/dev/null') }
      before_sockets = open_socket_map
      before = fetch.call
      after_sockets = open_socket_map
      new_sockets = after_sockets.reject { |fd, _| before_sockets.key?(fd) }
      high_fd = new_sockets.keys.max
      spacers.each(&:close)

      abort "expected new socket fd >= 20, got #{new_sockets.inspect}" if high_fd && high_fd < 20
      soft_limit = high_fd || 20
      _, hard_limit = Process.getrlimit(Process::RLIMIT_NOFILE)

      rd, wr = IO.pipe
      pid = fork do
        rd.close
        Process.setrlimit(Process::RLIMIT_NOFILE, soft_limit, hard_limit)
        multi.close
        GC.start
        child_sockets = open_socket_map
        retained = (child_sockets.values & new_sockets.values).length
        wr.write("retained=#{retained}\n")
        wr.close
        exit
      end
      wr.close
      child_out = rd.read
      rd.close
      _, st = Process.wait2(pid)
      abort "child failed: #{st}" unless st.success?

      sleep 0.03
      after = fetch.call
      multi.close
      puts "#{child_out.strip} connections=#{before},#{after}"
    RUBY

    assert_equal '1,1', output[/connections=(\S+)/, 1],
                 "parent had to reconnect after child dup2() failed: #{output}"
    if File.directory?('/proc/self/fd')
      assert_equal 0, output[/retained=(\d+)/, 1].to_i,
                   "child retained inherited socket after dup2() failure: #{output}"
    end
  end

  # Curl::Multi.get's plain fast path must accept any collection implementing
  # #each, not only objects implementing #to_a.
  def test_multi_get_accepts_each_only_collection
    server = start_server
    each_only = Object.new
    urls = [server.url('/size/10'), server.url('/size/20')]
    each_only.define_singleton_method(:each) { |&blk| urls.each(&blk) }

    sizes = []
    Curl::Multi.get(each_only) { |easy| sizes << easy.body_str.bytesize }
    assert_equal [10, 20], sizes.sort
  end

  # ObjectSpace.memsize_of may inspect a Curl::Easy or Curl::Multi from another
  # Ruby thread while libcurl grows response buffers or tracked socket arrays
  # without the GVL. Verify concurrent inspection is safe and post-perform
  # memsize still accounts for the unread native response buffer.
  def test_memsize_of_during_concurrent_gvl_free_transfer
    require 'objspace'
    server = start_server
    multi = Curl::Multi.new
    easy = Curl::Easy.new(server.url('/paused/200000'))
    multi.add(easy)

    started = Queue.new
    stop = false
    samples = 0
    inspector = Thread.new do
      until stop
        es = ObjectSpace.memsize_of(easy)
        ms = ObjectSpace.memsize_of(multi)
        raise "unexpected memsize: easy=#{es} multi=#{ms}" unless es > 0 && ms > 0
        samples += 1
        started << true if samples == 1
        Thread.pass
      end
    end
    started.pop

    begin
      multi.perform
    ensure
      stop = true
      inspector.join
    end

    assert_operator samples, :>, 0
    assert_operator ObjectSpace.memsize_of(easy), :>=, 200_000
    assert_equal 200_000, easy.body_str.bytesize
    assert_operator ObjectSpace.memsize_of(easy), :<, 200_000
  ensure
    multi.close if multi
  end

  private

  def start_server(**options, &on_request)
    server = KeepAliveServer.new(**options, &on_request)
    @servers << server
    server
  end

  def reset_implicit_pool
    Curl::Easy.reset_thread_multi! if Curl::Easy.respond_to?(:reset_thread_multi!)
  end

  def memcheck?
    !!ENV['RUBY_MEMCHECK_RUNNING']
  end

  def omit_if_threads_cannot_overlap
    omit('valgrind runs one thread at a time, which hides GVL races') if memcheck?
  end

  def omit_unless_rss_is_measurable
    omit('process memory is not meaningful under valgrind') if memcheck?
    omit('needs /proc or ps to read process memory') if WINDOWS
  end

  # +transfer+ runs one large transfer on +easy+ and puts the String returned
  # by a mid-transfer body_str in $live_body.
  #
  # Another thread keeps calling String#count on it. That holds the GVL from
  # start to finish, so the String can only grow meanwhile if curb appends
  # without the GVL. If the append also moves the String, #count segfaults.
  def assert_body_append_holds_the_gvl(transfer)
    omit_if_threads_cannot_overlap
    server = start_server
    size = 8_000_000

    output = assert_client_succeeds(<<-RUBY, server.url("/paused/#{size}"), server.url('/size/5'))
      $live_body = nil
      $grew = 0
      Thread.new do
        loop do
          if (body = $live_body)
            before = body.bytesize
            body.count('x')
            $grew += 1 if body.bytesize != before
          end
          Thread.pass
        end
      end

      4.times do
        multi = Curl::Multi.new
        easy = Curl::Easy.new(ARGV[0])
        #{transfer}
        abort 'body_str was never read during the transfer' unless $live_body
        abort 'body is incomplete' unless easy.body_str.count('x') == #{size}
        $live_body = nil
        multi.close
      end
      puts 'grew=' + $grew.to_s
    RUBY

    grew = output[/grew=(\d+)/, 1].to_i
    assert_operator grew, :<, 10,
                    "body_str grew #{grew} times while another thread held the GVL"
  end

  # Pins an unresolvable name to the test server, then requests that name from
  # an easy without the pin. That request has no way to reach the server.
  def assert_resolve_stays_private(server)
    host = 'curb-pinned-host.invalid'
    url = server.url('/', host: host)

    pinned = Curl::Easy.new(url)
    pinned.proxy_url = ''
    pinned.resolve = ["#{host}:#{server.port}:127.0.0.1"]
    pinned.perform
    assert_equal 1, server.requests.length

    plain = Curl::Easy.new(url)
    plain.proxy_url = ''
    plain.connect_timeout = 5
    begin
      plain.perform
    rescue Curl::Err::CurlError
      nil
    end

    assert_equal 1, server.requests.length,
                 "a request without resolve used another easy's pinned address"
  end

  def self_signed_context
    @@self_signed_context ||= begin
      key = OpenSSL::PKey::RSA.new(2048)
      cert = OpenSSL::X509::Certificate.new
      cert.version = 2
      cert.serial = 1
      cert.subject = cert.issuer = OpenSSL::X509::Name.parse('/CN=127.0.0.1')
      cert.public_key = key.public_key
      cert.not_before = Time.now - 60
      cert.not_after = Time.now + 3600
      cert.sign(key, OpenSSL::Digest.new('SHA256'))

      context = OpenSSL::SSL::SSLContext.new
      context.cert = cert
      context.key = key
      context
    end
  end

  # Runs +script+ in a new Ruby process and returns its output. Fails if the
  # process crashes, hangs or exits with an error.
  def assert_client_succeeds(script, *args)
    limit = memcheck? ? 300 : 30
    log = Tempfile.new('curb-client')
    options = { [:out, :err] => log.path }
    options[:rlimit_core] = 0 unless WINDOWS
    pid = Process.spawn(RbConfig.ruby, '-I', $LIBDIR, '-I', $EXTDIR,
                        '-e', CLIENT_PRELUDE + script, *args, options)

    status = nil
    deadline = Process.clock_gettime(Process::CLOCK_MONOTONIC) + limit
    until status
      _, status = Process.wait2(pid, Process::WNOHANG)
      break if status || Process.clock_gettime(Process::CLOCK_MONOTONIC) > deadline
      sleep 0.005
    end

    output = File.binread(log.path)
    assert status, "client hung and was killed after #{limit}s\n#{client_error(output)}"
    assert status.success?, "client failed: #{status}\n#{client_error(output)}"
    output
  ensure
    if pid && status.nil?
      Process.kill(:KILL, pid)
      Process.wait(pid)
    end
    log.close! if log
  end

  # A Ruby crash report runs to thousands of lines. Show what matters.
  def client_error(output)
    lines = output.force_encoding('UTF-8').scrub.lines
    (lines.grep(/\[BUG\]/).first(1) + lines.first(3)).uniq.join
  end
end
