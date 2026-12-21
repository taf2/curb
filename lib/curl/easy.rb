# frozen_string_literal: true
require 'curl/download'
module Curl
  class Easy
    class << self
      def deferred_multi_close_state
        Curl.__send__(:ractor_local_state)
      end
      private :deferred_multi_close_state

      def deferred_multi_close_mutex
        state = deferred_multi_close_state
        state[:deferred_multi_close_mutex] ||= Mutex.new
      end

      def deferred_multi_closes
        state = deferred_multi_close_state
        deferred_multi_close_mutex.synchronize do
          (state[:deferred_multi_closes] ||= []).dup
        end
      end

      def release_deferred_multi_close(multi, easy)
        if easy && multi.requests[easy.object_id]
          begin
            multi.remove(easy)
          rescue StandardError
            # Deferred cleanup only applies to implicit single-easy multis, so
            # clear any stale Ruby bookkeeping and continue closing the handle.
            multi.instance_variable_set(:@requests, {})
          end
        else
          multi.instance_variable_set(:@requests, {})
        end

        multi.instance_variable_set(:@deferred_close, false)
        multi._close
        true
      rescue StandardError
        false
      end

      def defer_multi_close(multi, easy, owner: Thread.current)
        state = deferred_multi_close_state
        deferred_multi_close_mutex.synchronize do
          state[:deferred_multi_closes] ||= []
          return if state[:deferred_multi_closes].any? { |entry| entry[:multi].equal?(multi) }

          multi.instance_variable_set(:@deferred_close, true)
          state[:deferred_multi_closes] << { multi: multi, easy: easy, owner: owner }
        end
      end

      def flush_deferred_multi_closes(all_threads: false)
        state = deferred_multi_close_state
        # Fast path: nothing queued, so skip the mutex and list partitioning.
        # A close queued concurrently by another thread is picked up next time.
        queued = state[:deferred_multi_closes]
        return if queued.nil? || queued.empty?

        pending = deferred_multi_close_mutex.synchronize do
          deferred_closes = (state[:deferred_multi_closes] ||= [])

          if all_threads
            deferred_closes.shift(deferred_closes.length)
          else
            owner = Thread.current
            remaining = []
            current = []

            deferred_closes.each do |entry|
              if entry[:owner].equal?(owner)
                current << entry
              else
                remaining << entry
              end
            end

            state[:deferred_multi_closes] = remaining
            current
          end
        end

        pending.each do |entry|
          multi = entry[:multi]
          easy = entry[:easy]

          unless release_deferred_multi_close(multi, easy)
            defer_multi_close(multi, easy, owner: entry[:owner])
          end
        end
      end

      def checkout_implicit_multi
        slot = Thread.current.thread_variable_get(:__curb_implicit_multi)
        if slot && slot[:pid] != Process.pid
          Thread.current.thread_variable_set(:__curb_implicit_multi, nil)
          slot = nil
        end

        if slot && !slot[:in_use]
          slot[:in_use] = true
          return [slot[:multi], slot]
        end

        multi = Curl::Multi.new
        if slot.nil?
          slot = { multi: multi, pid: Process.pid, in_use: true }
          Thread.current.thread_variable_set(:__curb_implicit_multi, slot)
          [multi, slot]
        else
          # Nested perform while this thread's shared pool is active: use a
          # private multi for the inner transfer and close it on completion.
          [multi, nil]
        end
      end

      def checkin_implicit_multi(slot, discard: false)
        return unless slot

        slot[:in_use] = false
        if discard
          current = Thread.current.thread_variable_get(:__curb_implicit_multi)
          Thread.current.thread_variable_set(:__curb_implicit_multi, nil) if current.equal?(slot)
        end
      end

      def reset_thread_multi!
        slot = Thread.current.thread_variable_get(:__curb_implicit_multi)
        return false unless slot

        Thread.current.thread_variable_set(:__curb_implicit_multi, nil)
        if slot[:pid] == Process.pid && !slot[:in_use]
          release_deferred_multi_close(slot[:multi], nil)
        end
        true
      end
    end

    at_exit do
      flush_deferred_multi_closes(all_threads: true)
    end
    
    alias_method :_curb_native_close, :close
    alias_method :_curb_native_multi_set, :multi=
    alias_method :_curb_native_reset, :reset
    
    def close
      previous_multi = self.multi
      result = _curb_native_close
      __curb_clear_safety_override!
      previous_multi.__send__(:__unregister_idle_easy_reference, self) if previous_multi
      result
    end
    
    def multi=(multi)
      previous_multi = self.multi
      return multi if previous_multi.equal?(multi)

      if previous_multi && previous_multi.requests[self.object_id]
        previous_multi.remove(self)
      end

      result = _curb_native_multi_set(multi)
      previous_multi.__send__(:__unregister_idle_easy_reference, self) if previous_multi
      multi.__send__(:__register_idle_easy_reference, self) if multi
      result
    end

    def reset
      result = _curb_native_reset
      __curb_clear_safety_override!
      result
    end
    
    alias post http_post
    alias put http_put
    alias body body_str
    alias head header_str

    class Error < StandardError
      attr_accessor :message, :code
      def initialize(code, msg)
        self.message = msg
        self.code = code
      end
    end

    STATUS_LINE_RE = /^HTTP\/\d(?:\.\d)?[ \t]+(\d+(?:[ \t]+[^\r\n]*)?)\r\n/
    private_constant :STATUS_LINE_RE

    #
    # call-seq:
    #   easy.status  => String
    #
    def status
      # Matches the last HTTP Status-Line at start of line, avoiding header spoofing
      # and quadratic regex backtracking while supporting HTTP/2 status lines without reason phrase.
      last_status = nil
      self.header_str.to_s.scan(STATUS_LINE_RE) { |match| last_status = match[0] }
      last_status&.strip
    end

    SYMBOL_TO_CURLOPT = Curl.constants.each_with_object({}) do |const_name, map|
      name = const_name.to_s
      next unless name.start_with?('CURLOPT_')
      map[name[8..-1].downcase.to_sym] = Curl.const_get(const_name)
    end.freeze
    private_constant :SYMBOL_TO_CURLOPT

    VALID_PROTOCOL_NAMES = %w[
      dict file ftp ftps gopher gophers http https imap imaps ldap ldaps
      mqtt pop3 pop3s rtmp rtmpe rtmps rtmpt rtmpte rtmpts rtsp scp sftp
      smb smbs smtp smtps telnet tftp ws wss
    ].each_with_object({}) do |name, map|
      frozen_name = name.freeze
      map[frozen_name] = frozen_name
      map[frozen_name.to_sym] = frozen_name
    end.freeze
    private_constant :VALID_PROTOCOL_NAMES

    HTTP_HTTPS_PROTOCOLS_STR = "http,https".freeze
    CURLOPT_PROTOCOLS_STR_OPT = Curl.const_defined?(:CURLOPT_PROTOCOLS_STR) ? Curl::CURLOPT_PROTOCOLS_STR : nil
    CURLOPT_PROTOCOLS_OPT = Curl.const_defined?(:CURLOPT_PROTOCOLS) ? Curl::CURLOPT_PROTOCOLS : nil
    CURLOPT_REDIR_PROTOCOLS_STR_OPT = Curl.const_defined?(:CURLOPT_REDIR_PROTOCOLS_STR) ? Curl::CURLOPT_REDIR_PROTOCOLS_STR : nil
    CURLOPT_REDIR_PROTOCOLS_OPT = Curl.const_defined?(:CURLOPT_REDIR_PROTOCOLS) ? Curl::CURLOPT_REDIR_PROTOCOLS : nil
    CURLOPT_REQUEST_TARGET_OPT = Curl.const_defined?(:CURLOPT_REQUEST_TARGET) ? Curl::CURLOPT_REQUEST_TARGET : nil
    private_constant :HTTP_HTTPS_PROTOCOLS_STR,
                     :CURLOPT_PROTOCOLS_STR_OPT, :CURLOPT_PROTOCOLS_OPT,
                     :CURLOPT_REDIR_PROTOCOLS_STR_OPT, :CURLOPT_REDIR_PROTOCOLS_OPT,
                     :CURLOPT_REQUEST_TARGET_OPT

    #
    # call-seq:
    #   easy.set :sym|Fixnum, value
    #
    # set options on the curl easy handle see http://curl.haxx.se/libcurl/c/curl_easy_setopt.html
    #
    def set(opt,val)
      if opt.is_a?(Symbol)
        option = SYMBOL_TO_CURLOPT[opt] || sym2curl(opt)
      else
        option = opt.to_i
      end

      begin
        setopt(option, val)
      rescue TypeError
        raise TypeError, "Curb doesn't support setting #{opt} [##{option}] option"
      end
    end

    #
    # call-seq:
    #   easy.sym2curl :symbol => Fixnum
    #
    #  translates ruby symbols to libcurl options
    #
    def sym2curl(opt)
      if opt.is_a?(Symbol)
        cached = SYMBOL_TO_CURLOPT[opt]
        return cached if cached
      end
      Curl.const_get("CURLOPT_#{opt.to_s.upcase}")
    end

    def allowed_protocols=(protocols)
      set_protocol_allowlist(CURLOPT_PROTOCOLS_STR_OPT, CURLOPT_PROTOCOLS_OPT, protocols)
    end

    def allowed_redirect_protocols=(protocols)
      set_protocol_allowlist(CURLOPT_REDIR_PROTOCOLS_STR_OPT, CURLOPT_REDIR_PROTOCOLS_OPT, protocols)
    end

    def safe_http!(options = nil)
      options = Curl.__send__(:safe_http_options, options)
      config = Curl.__send__(:ractor_local_state)[:safety_config] || Curl::SafetyConfig::DEFAULT_INSTANCE
      max_body_bytes = options.key?(:max_body_bytes) ? Curl::SafetyConfig.normalize_max_body_bytes(options[:max_body_bytes]) : config.max_body_bytes
      timeout = options.key?(:timeout) ? Curl::SafetyConfig.normalize_timeout(options[:timeout]) : config.timeout
      max_redirects = options.key?(:max_redirects) ? Curl::SafetyConfig.normalize_max_redirects(options[:max_redirects]) : config.max_redirects
      __curb_set_safety_override!(
        :protocols => Curl::SafetyConfig::DEFAULT_PROTOCOLS,
        :redirect_protocols => Curl::SafetyConfig::DEFAULT_PROTOCOLS,
        :network_policy => :public,
        :max_body_bytes => max_body_bytes,
        :timeout => timeout,
        :max_redirects => max_redirects
      )
    end

    private

    def __curb_set_safety_override!(options)
      override = (defined?(@__curb_safety_override) && @__curb_safety_override) ? @__curb_safety_override.dup : {}
      if options.key?(:protocols)
        p = options[:protocols]
        override[:protocols] = p.equal?(Curl::SafetyConfig::DEFAULT_PROTOCOLS) ? p : Array(p).map { |protocol| protocol.to_s.downcase.to_sym }.freeze
      end
      if options.key?(:redirect_protocols)
        rp = options[:redirect_protocols]
        override[:redirect_protocols] = rp.equal?(Curl::SafetyConfig::DEFAULT_PROTOCOLS) ? rp : Array(rp).map { |protocol| protocol.to_s.downcase.to_sym }.freeze
      end
      override[:max_body_bytes] = options[:max_body_bytes] if options.key?(:max_body_bytes)
      override[:network_policy] = options[:network_policy] if options.key?(:network_policy)
      override[:timeout] = options[:timeout] if options.key?(:timeout)
      override[:max_redirects] = options[:max_redirects] if options.key?(:max_redirects)
      @__curb_safety_override = override
      @__curb_safety_override_generation = __curb_safety_override_generation + 1
      Curl.__send__(:apply_safety!, self) if Curl.respond_to?(:apply_safety!, true)
      self
    end

    def __curb_clear_safety_override!
      had_override = defined?(@__curb_safety_override) && @__curb_safety_override
      return unless had_override
      return if frozen?

      @__curb_safety_override = nil
      @__curb_safety_override_generation = __curb_safety_override_generation + 1
    end

    def __curb_safety_override
      defined?(@__curb_safety_override) ? @__curb_safety_override : nil
    end

    def __curb_safety_override_generation
      defined?(@__curb_safety_override_generation) ? @__curb_safety_override_generation : 0
    end

    def set_protocol_allowlist(str_opt, bitmask_opt, protocols)
      if str_opt
        if protocols.is_a?(Array)
          len = protocols.length
          raise ArgumentError, "at least one protocol is required" if len == 0

          if len == 2 &&
             (protocols[0] == :http || protocols[0] == "http") &&
             (protocols[1] == :https || protocols[1] == "https")
            setopt(str_opt, HTTP_HTTPS_PROTOCOLS_STR)
            return protocols
          elsif len == 1
            raw = protocols[0]
            name = VALID_PROTOCOL_NAMES[raw] || VALID_PROTOCOL_NAMES[raw.to_s.downcase]
            raise ArgumentError, "unsupported protocol: #{raw.to_s.downcase.inspect}" unless name
            setopt(str_opt, name)
            return protocols
          end

          list = protocols
        else
          list = Array(protocols)
          raise ArgumentError, "at least one protocol is required" if list.empty?
        end

        joined = +""
        list.each_with_index do |protocol, idx|
          name = VALID_PROTOCOL_NAMES[protocol] || VALID_PROTOCOL_NAMES[protocol.to_s.downcase]
          raise ArgumentError, "unsupported protocol: #{protocol.to_s.downcase.inspect}" unless name
          joined << "," if idx > 0
          joined << name
        end

        setopt(str_opt, joined)
      elsif bitmask_opt
        list = protocols.is_a?(Array) ? protocols : Array(protocols)
        raise ArgumentError, "at least one protocol is required" if list.empty?

        mask = 0
        list.each do |protocol|
          name = VALID_PROTOCOL_NAMES[protocol] || protocol.to_s.downcase
          const_name = "CURLPROTO_#{name.upcase}"
          raise ArgumentError, "unsupported protocol: #{name.inspect}" unless Curl.const_defined?(const_name)

          mask |= Curl.const_get(const_name)
        end

        setopt(bitmask_opt, mask)
      else
        raise NotImplementedError, "protocol allowlists are not supported by this libcurl"
      end

      protocols
    end

    public

    #
    # call-seq:
    #   easy.perform                                     => true
    #
    # Transfer the currently configured URL using the options set for this
    # Curl::Easy instance. If this is an HTTP URL, it will be transferred via
    # the configured HTTP Verb.
    #
    def perform
      # Validate eagerly so an unsafe request raises in the caller (and not in
      # a shared scheduler driver fiber). Multi#add re-applies it as well.
      Curl.__send__(:apply_safety!, self) if Curl.__send__(:safety_active_for?, self)
      self.class.flush_deferred_multi_closes

      if Curl.scheduler_active? && self.multi.nil?
        ret = Curl.perform_with_scheduler(self)
      else
        explicit_multi = self.multi
        implicit_slot = nil
        raised = false

        if explicit_multi
          multi = explicit_multi
        else
          multi, implicit_slot = self.class.checkout_implicit_multi
        end

        begin
          multi.add(self)
          ret = multi.perform
          multi.remove(self) if self.multi.equal?(multi)
        rescue Exception
          raised = true
          raise
        ensure
          if explicit_multi
            if Curl::Multi.autoclose
              multi.__send__(:_autoclose)
              self.multi = nil if self.multi.equal?(multi)
            else
              self.multi = multi
            end
          else
            discard = raised || implicit_slot.nil?
            if discard
              unless self.class.release_deferred_multi_close(multi, self)
                self.class.defer_multi_close(multi, self)
              end
            elsif Curl::Multi.autoclose
              multi.__send__(:_autoclose)
            end
            self.multi = nil if self.multi.equal?(multi)
            self.class.checkin_implicit_multi(implicit_slot, discard: raised)
          end
        end
      end

      if (callback_error = _take_callback_error)
        raise callback_error
      end

      if respond_to?(:unsafe_destination_error) && (unsafe_destination_error = self.unsafe_destination_error)
        raise Curl::Err::UnsafeDestinationError, unsafe_destination_error
      end

      if self.last_result != 0 && self.on_failure.nil?
        err_class, err_summary = Curl::Easy.error(self.last_result)
        err_detail = self.last_error
        raise err_class.new([err_summary, err_detail].compact.join(": "))
      end

      ret
    end

    #
    # call-seq:

    #
    # easy = Curl::Easy.new
    # easy.nosignal = true
    #
    def nosignal=(onoff)
      setopt(Curl::CURLOPT_NOSIGNAL, !!onoff)
    end

    #
    # call-seq:
    #   easy = Curl::Easy.new("url") do|c|
    #    c.delete = true
    #   end
    #   easy.perform
    #
    def delete=(onoff)
      setopt(Curl::CURLOPT_CUSTOMREQUEST, onoff ? 'DELETE' : nil)
      onoff
    end
    #
    # call-seq:
    #
    #  easy = Curl::Easy.new("url")
    #  easy.version = Curl::HTTP_2_0
    #  easy.http_version = Curl::HTTP_1_1
    #  easy.http_version = Curl::HTTP_1_0
    #  easy.http_version = Curl::HTTP_NONE
    #
    def version=(http_version)
      self.http_version = http_version
    end

    def version
      http_version
    end

    #
    # call-seq:
    #   easy.url = "http://some.url/"                    => "http://some.url/"
    #
    # Set the URL for subsequent calls to +perform+. It is acceptable
    # (and even recommended) to reuse Curl::Easy instances by reassigning
    # the URL between calls to +perform+.
    #
    def url=(u)
      setopt(Curl::CURLOPT_URL, u)
    end

    #
    # call-seq:
    #   easy.proxy_url = string                          => string
    #
    # Set the URL of the HTTP proxy to use for subsequent calls to +perform+.
    # The URL should specify the the host name or dotted IP address. To specify
    # port number in this string, append :[port] to the end of the host name.
    # The proxy string may be prefixed with [protocol]:// since any such prefix
    # will be ignored. The proxy's port number may optionally be specified with
    # the separate option proxy_port .
    #
    # When you tell the library to use an HTTP proxy, libcurl will transparently
    # convert operations to HTTP even if you specify an FTP URL etc. This may have
    # an impact on what other features of the library you can use, such as
    # FTP specifics that don't work unless you tunnel through the HTTP proxy. Such
    # tunneling is activated with proxy_tunnel = true.
    #
    # libcurl respects the environment variables *http_proxy*, *ftp_proxy*,
    # *all_proxy* etc, if any of those is set. The proxy_url option does however
    # override any possibly set environment variables.
    #
    # Starting with libcurl 7.14.1, the proxy host string given in environment
    # variables can be specified the exact same way as the proxy can be set with
    # proxy_url, including protocol prefix (http://) and embedded user + password.
    #
    def proxy_url=(url)
      setopt(Curl::CURLOPT_PROXY, url)
    end

    #
    # call-seq:
    #   easy.request_target = string                    => string
    #
    # Set the request-target used in the HTTP request line (libcurl CURLOPT_REQUEST_TARGET).
    # Useful for absolute-form request targets (e.g., when speaking to proxies) or
    # special targets like "*" (OPTIONS *). Requires libcurl with CURLOPT_REQUEST_TARGET support.
    #
    def request_target=(value)
      if CURLOPT_REQUEST_TARGET_OPT
        setopt(CURLOPT_REQUEST_TARGET_OPT, value)
      else
        raise NotImplementedError, "CURLOPT_REQUEST_TARGET is not supported by this libcurl"
      end
    end

    def ssl_verify_host=(value)
      value = 2 if value.equal?(true)
      value = 0 if value.equal?(false)
      self.ssl_verify_host_integer=value
    end

    #
    # call-seq:
    #   easy.ssl_verify_host?                            => boolean
    #
    # Deprecated: call easy.ssl_verify_host instead
    # can be one of [0,1,2]
    #
    # Determine whether this Curl instance will verify that the server cert
    # is for the server it is known as.
    #
    def ssl_verify_host?
      ssl_verify_host.nil? ? false : (ssl_verify_host > 0)
    end

    #
    # call-seq:
    #   easy.interface = string                          => string
    #
    # Set the interface name to use as the outgoing network interface.
    # The name can be an interface name, an IP address or a host name.
    #
    def interface=(value)
      set :interface, value
    end

    #
    # call-seq:
    #   easy.userpwd = string                            => string
    #
    # Set the username/password string to use for subsequent calls to +perform+.
    # The supplied string should have the form "username:password"
    #
    def userpwd=(value)
      set :userpwd, value
    end

    #
    # call-seq:
    #   easy.proxypwd = string                           => string
    #
    # Set the username/password string to use for proxy connection during
    # subsequent calls to +perform+. The supplied string should have the
    # form "username:password"
    #
    def proxypwd=(value)
      set :proxyuserpwd, value
    end

    #
    # call-seq:
    #   easy.cookies = "name1=content1; name2=content2;" => string
    #
    # Set the manual Cookie request header for this Curl::Easy instance.
    # The format of the string should be NAME=CONTENTS, where NAME is the cookie name and
    # CONTENTS is what the cookie should contain. Set multiple cookies in one string like this:
    # "name1=content1; name2=content2;".
    #
    # Notes:
    # - This only affects the outgoing Cookie header (libcurl CURLOPT_COOKIE) and does NOT
    #   alter the internal libcurl cookie engine (which stores cookies from Set-Cookie).
    # - To change cookies stored in the engine, use {#cookielist} / {#cookielist=} or
    #   {#set} with :cookielist.
    # - To clear a previously set manual Cookie header, assign an empty string ('').
    #   Assigning +nil+ has no effect in current curb versions.
    #
    def cookies=(value)
      set :cookie, value
    end

    #
    # call-seq:
    #   easy.cookiefile = string                         => string
    #
    # Set a file that contains cookies to be sent in subsequent requests by this Curl::Easy instance.
    #
    # *Note* that you must set enable_cookies true to enable the cookie
    # engine, or this option will be ignored.
    #
    # Note: assigning +nil+ has no effect; pass a path string to use a cookie file.
    #
    def cookiefile=(value)
      set :cookiefile, value
    end

    #
    # call-seq:
    #   easy.cookiejar = string                          => string
    #
    # Set a cookiejar file to use for this Curl::Easy instance. Cookies from the response
    # will be written into this file.
    #
    # *Note* that you must set enable_cookies true to enable the cookie
    # engine, or this option will be ignored.
    #
    # Note: assigning +nil+ has no effect; pass a path string to persist cookies to a file.
    #
    def cookiejar=(value)
      set :cookiejar, value
    end

    #
    # call-seq:
    #   easy.cookielist = string                         => string
    #
    # Modify cookies in libcurl's internal cookie engine (CURLOPT_COOKIELIST).
    # Accepts a Set-Cookie style string, one or more lines in Netscape cookie file format,
    # or one of the special commands: "ALL" (clear), "SESS" (remove session cookies),
    # "FLUSH" (write to jar), "RELOAD" (reload from file).
    #
    # Examples:
    #   easy.cookielist = "Set-Cookie: session=42; Domain=example.com; Path=/;"
    #   easy.cookielist = [
    #     ['.example.com', 'TRUE', '/', 'FALSE', 0, 'c1', 'v1'].join("\t"),
    #     ['.example.com', 'TRUE', '/', 'FALSE', 0, 'c2', 'v2'].join("\t"),
    #     ''
    #   ].join("\n")
    #   easy.cookielist = 'ALL'   # clear all cookies in the engine
    #
    def cookielist=(value)
      set :cookielist, value
    end

    #
    # call-seq:
    #  easy = Curl::Easy.new("url") do|c|
    #   c.head = true
    #  end
    #  easy.perform
    #
    def head=(onoff)
      setopt(Curl::CURLOPT_NOBODY, onoff)
    end

    #
    # call-seq:
    #   easy.follow_location = boolean                   => boolean
    #
    # Configure whether this Curl instance will follow Location: headers
    # in HTTP responses. Redirects will only be followed to the extent
    # specified by +max_redirects+.
    #
    def follow_location=(onoff)
      setopt(Curl::CURLOPT_FOLLOWLOCATION, onoff)
    end

    #
    # call-seq:
    #   easy.http_head                                   => true
    #
    # Request headers from the currently configured URL using the HEAD
    # method and current options set for this Curl::Easy instance. This
    # method always returns true, or raises an exception (defined under
    # Curl::Err) on error.
    #
    def http_head
      setopt(Curl::CURLOPT_NOBODY, true)
      ret = self.perform
      setopt(Curl::CURLOPT_NOBODY, false)
      ret
    end

    #
    # call-seq:
    #   easy.http_get                                    => true
    #
    # GET the currently configured URL using the current options set for
    # this Curl::Easy instance. This method always returns true, or raises
    # an exception (defined under Curl::Err) on error.
    #
    def http_get
      setopt(Curl::CURLOPT_HTTPGET, true)
      http :GET
    end
    alias get http_get

    #
    # call-seq:
    #   easy.http_delete
    #
    # DELETE the currently configured URL using the current options set for
    # this Curl::Easy instance. This method always returns true, or raises
    # an exception (defined under Curl::Err) on error.
    #
    def http_delete
      self.http :DELETE
    end
    alias delete http_delete

    class << self

      #
      # call-seq:
      #   Curl::Easy.perform(url) { |easy| ... }           => #<Curl::Easy...>
      #
      # Convenience method that creates a new Curl::Easy instance with
      # the specified URL and calls the general +perform+ method, before returning
      # the new instance. For HTTP URLs, this is equivalent to calling +http_get+.
      #
      # If a block is supplied, the new instance will be yielded just prior to
      # the +http_get+ call.
      #
      def perform(*args)
        c = Curl::Easy.new(*args)
        yield c if block_given?
        c.perform
        c
      end

      #
      # call-seq:
      #   Curl::Easy.http_get(url) { |easy| ... }          => #<Curl::Easy...>
      #
      # Convenience method that creates a new Curl::Easy instance with
      # the specified URL and calls +http_get+, before returning the new instance.
      #
      # If a block is supplied, the new instance will be yielded just prior to
      # the +http_get+ call.
      #
      def http_get(*args)
        c = Curl::Easy.new(*args)
        yield c if block_given?
        c.http_get
        c
      end

      #
      # call-seq:
      #   Curl::Easy.http_head(url) { |easy| ... }         => #<Curl::Easy...>
      #
      # Convenience method that creates a new Curl::Easy instance with
      # the specified URL and calls +http_head+, before returning the new instance.
      #
      # If a block is supplied, the new instance will be yielded just prior to
      # the +http_head+ call.
      #
      def http_head(*args)
        c = Curl::Easy.new(*args)
        yield c if block_given?
        c.http_head
        c
      end

      #
      # call-seq:
      #   Curl::Easy.http_put(url, data) {|c| ... }
      #   Curl::Easy.http_put(url, "some=urlencoded%20form%20data&and=so%20on") => true
      #   Curl::Easy.http_put(url, "some=urlencoded%20form%20data", "and=so%20on", ...) => true
      #   Curl::Easy.http_put(url, "some=urlencoded%20form%20data", Curl::PostField, "and=so%20on", ...) => true
      #   Curl::Easy.http_put(url, Curl::PostField, Curl::PostField ..., Curl::PostField) => true
      #
      # see easy.http_put
      #
      def http_put(*args)
        url = args.shift
        c = Curl::Easy.new(url)
        yield c if block_given?
        c.http_put(*args)
        c
      end

      #
      # call-seq:
      #   Curl::Easy.http_patch(url, data) {|c| ... }
      #   Curl::Easy.http_patch(url, "some=urlencoded%20form%20data&and=so%20on") => true
      #   Curl::Easy.http_patch(url, "some=urlencoded%20form%20data", "and=so%20on", ...) => true
      #   Curl::Easy.http_patch(url, "some=urlencoded%20form%20data", Curl::PostField, "and=so%20on", ...) => true
      #   Curl::Easy.http_patch(url, Curl::PostField, Curl::PostField ..., Curl::PostField) => true
      #
      # see easy.http_patch
      #
      def http_patch(*args)
        url = args.shift
        c = Curl::Easy.new(url)
        yield c if block_given?
        c.http_patch(*args)
        c
      end

      #
      # call-seq:
      #   Curl::Easy.http_post(url, "some=urlencoded%20form%20data&and=so%20on") => true
      #   Curl::Easy.http_post(url, "some=urlencoded%20form%20data", "and=so%20on", ...) => true
      #   Curl::Easy.http_post(url, "some=urlencoded%20form%20data", Curl::PostField, "and=so%20on", ...) => true
      #   Curl::Easy.http_post(url, Curl::PostField, Curl::PostField ..., Curl::PostField) => true
      #
      # POST the specified formdata to the currently configured URL using
      # the current options set for this Curl::Easy instance. This method
      # always returns true, or raises an exception (defined under
      # Curl::Err) on error.
      #
      # If you wish to use multipart form encoding, you'll need to supply a block
      # in order to set multipart_form_post true. See #http_post for more
      # information.
      #
      def http_post(*args)
        url = args.shift
        c = Curl::Easy.new url
        yield c if block_given?
        c.http_post(*args)
        c
      end

      #
      # call-seq:
      #   Curl::Easy.http_delete(url) { |easy| ... }       => #<Curl::Easy...>
      #
      # Convenience method that creates a new Curl::Easy instance with
      # the specified URL and calls +http_delete+, before returning the new instance.
      #
      # If a block is supplied, the new instance will be yielded just prior to
      # the +http_delete+ call.
      #
      def http_delete(*args)
        c = Curl::Easy.new(*args)
        yield c if block_given?
        c.http_delete
        c
      end

      # call-seq:
      #   Curl::Easy.download(url, filename = nil, options = {}) { |curl| ... }
      #
      # Stream the specified url (via perform) and save the data directly to the
      # supplied filename. The destination is written through a temporary file and
      # existing files are not overwritten unless <tt>:overwrite => true</tt> is
      # passed. When filename is omitted, the destination is safely derived from the
      # last URL path component in the current directory. Pass
      # <tt>:download_dir</tt> to treat the filename as a basename inside a trusted
      # directory and reject absolute, parent-directory, dotfile, and nested names.
      #
      # If a block is supplied, it will be passed the curl instance prior to the
      # perform call.
      #
      # *Note* that the semantics of the on_body handler are subtly changed when using
      # download, to account for the automatic routing of data to the specified file: The
      # data string is passed to the handler *before* it is written
      # to the file, allowing the handler to perform mutative operations where
      # necessary. As usual, the transfer will be aborted if the on_body handler
      # returns a size that differs from the data chunk size - in this case, the
      # offending chunk will *not* be written to the file, the file will be closed,
      # and a Curl::Err::AbortedByCallbackError will be raised.
      def download(url, filename = nil, download_options = {}, &blk)
        curl = Curl::Easy.new(url, &blk)
        _download_path, output, safe_output = Curl.prepare_download_output(url, filename, download_options)

        performed = false
        begin
          old_on_body = curl.on_body do |data|
            result = old_on_body ?  old_on_body.call(data) : data.length
            output << data if result == data.length
            result
          end
          curl.perform
          performed = true
        ensure
          if safe_output
            output.close(performed)
          else
            output.close rescue IOError
          end
        end

        return curl
      end
    end

    # Allow the incoming cert string to be file:password
    # but be careful to not use a colon from a windows file path
    # as the split point. Mimic what curl's main does
    if respond_to?(:cert=)
    alias_method :native_cert=, :cert=
    def cert=(cert_file)
      pos = cert_file.rindex(':')
      if pos && pos > 1
        self.native_cert= cert_file[0..pos-1]
        self.certpassword= cert_file[pos+1..-1]
      else
        self.native_cert= cert_file
      end
      self.cert
    end
    end

  end
end
