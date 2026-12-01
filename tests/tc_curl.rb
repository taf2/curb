require File.expand_path(File.join(File.dirname(__FILE__), 'helper'))

class TestCurl < Test::Unit::TestCase
  def test_get
    curl = Curl.get(TestServlet.url, {:foo => "bar"})
    assert_equal "GETfoo=bar", curl.body_str

    curl = Curl.options(TestServlet.url, {:foo => "bar"}) do|http|
      http.headers['Cookie'] = 'foo=1;bar=2'
    end
    assert_equal "OPTIONSfoo=bar", curl.body_str
  end

  def test_post
    curl = Curl.post(TestServlet.url, {:foo => "bar"})
    assert_equal "POST\nfoo=bar",  curl.body_str
  end

  def test_put
    curl = Curl.put(TestServlet.url, {:foo => "bar"})
    assert_equal "PUT\nfoo=bar",  curl.body_str
  end

  def test_patch
    curl = Curl.patch(TestServlet.url, {:foo => "bar"})
    assert_equal "PATCH\nfoo=bar", curl.body_str
  end

  def test_options
    curl = Curl.options(TestServlet.url, {:foo => "bar"})
    assert_equal "OPTIONSfoo=bar", curl.body_str
  end

  def test_urlalize_without_extra_params
    url_no_params = 'http://localhost/test'
    url_with_params = 'http://localhost/test?a=1'

    assert_equal(url_no_params, Curl.urlalize(url_no_params))
    assert_equal(url_with_params, Curl.urlalize(url_with_params))
  end

  def test_urlalize_with_nil_as_params
    url = 'http://localhost/test'
    assert_equal(url, Curl.urlalize(url, nil))
  end

  def test_get_validates_and_normalizes_urls_without_query_params
    [nil, {}].each do |params|
      assert_equal 'http://example.com', Curl.urlalize('HTTP://example.com:80', params)
      assert_raise(URI::InvalidURIError) do
        Curl.get('http://bad host/', params) { flunk 'invalid URL reached the request block' }
      end
    end
  end

  def test_urlalize_with_extra_params
    url_no_params = 'http://localhost/test'
    url_with_params = 'http://localhost/test?a=1'
    extra_params = { :b => 2 }

    expected_url_no_params = 'http://localhost/test?b=2'
    expected_url_with_params = 'http://localhost/test?a=1&b=2'

    assert_equal(expected_url_no_params, Curl.urlalize(url_no_params, extra_params))
    assert_equal(expected_url_with_params, Curl.urlalize(url_with_params, extra_params))
  end

  def test_urlalize_does_not_strip_trailing_?
    url_empty_params = 'http://localhost/test?'
    assert_equal(url_empty_params, Curl.urlalize(url_empty_params))
  end

  def test_urlalize_with_empty_encoded_params_and_false
    assert_equal('http://localhost/test?a=1', Curl.urlalize('http://localhost/test?a=1', { :b => [] }))
    assert_equal('http://localhost/test', Curl.urlalize('http://localhost/test', { :b => [] }))
    assert_equal('http://localhost/test', Curl.urlalize('http://localhost/test', false))
  end

  def test_postalize_empty_returns_mutable_string
    [Curl.postalize, Curl.postalize({}), Curl.postalize(nil)].each do |body|
      assert_equal('', body)
      assert_false(body.frozen?, 'Curl.postalize should return a mutable string')
      body << 'a=1'
      assert_equal('a=1', body)
    end
  end

  include TestServerMethods

  def setup
    server_setup
  end
end
