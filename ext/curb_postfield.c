/* curb_postfield.c - Field class for POST method
 * Copyright (c)2006 Ross Bamford. 
 * Licensed under the Ruby License. See LICENSE for details.
 * 
 * $Id: curb_postfield.c 30 2006-12-09 12:30:24Z roscopeco $
 */
#include "curb_postfield.h"
#include "curb_errors.h"

extern VALUE mCurl;

static ID idCall;
static ID idToS;

#ifdef RDOC_NEVER_DEFINED
  mCurl = rb_define_module("Curl");
#endif

VALUE cCurlPostField;


/* ================= APPEND FORM FUNC ================ */

/* Snapshot before invoking further Ruby coercions. Native storage is private
 * to this request and cannot move under GC or require VM-global GC roots. */
static ruby_curl_form_string *form_string_snapshot(VALUE value, ruby_curl_form_string **strings) {
  ruby_curl_form_string *entry;
  long length;
  StringValue(value);
  length = RSTRING_LEN(value);
  /* One allocation for the list entry, payload and terminating NUL. */
  entry = ruby_xmalloc(sizeof(*entry) + (size_t)length + 1);
  entry->data = (char *)(entry + 1);
  entry->length = length;
  memcpy(entry->data, RSTRING_PTR(value), (size_t)length);
  entry->data[length] = '\0';
  entry->next = *strings;
  *strings = entry;
  RB_GC_GUARD(value);
  return entry;
}

static void free_form_strings_until(ruby_curl_form_string **strings,
                                    ruby_curl_form_string *stop) {
  while (*strings != stop) {
    ruby_curl_form_string *next = (*strings)->next;
    xfree(*strings);
    *strings = next;
  }
}

void free_form_strings(ruby_curl_form_string *strings) {
  free_form_strings_until(&strings, NULL);
}

void append_to_form(VALUE self,
                    struct curl_httppost **first,
                    struct curl_httppost **last,
                    ruby_curl_form_string **strings) {
  ruby_curl_postfield *rbcpf;
  CURLFORMcode result = -1;
  ruby_curl_form_string *name, *content = NULL, *remote = NULL, *local = NULL, *type = NULL;
  ruby_curl_form_string *previous_strings = *strings;
  int is_file;
  struct curl_forms form[8];
  int n = 0;

  TypedData_Get_Struct(self, ruby_curl_postfield, &ruby_curl_postfield_data_type, rbcpf);
  if (NIL_P(rbcpf->name)) {
    rb_raise(eCurlErrInvalidPostField, "Cannot post unnamed field");
  }
  is_file = !NIL_P(rbcpf->local_file) || !NIL_P(rbcpf->remote_file);
  if (!NIL_P(rbcpf->content_proc)) {
    VALUE buf = rb_funcall(rbcpf->content_proc, idCall, 1, self);
    StringValue(buf);
    CURB_OBJ_WRITE(self, &rbcpf->buffer_str, buf);
    content = form_string_snapshot(buf, strings);
  } else if (!NIL_P(rbcpf->content)) {
    VALUE c = rbcpf->content;
    StringValue(c);
    if (c != rbcpf->content) {
      CURB_OBJ_WRITE(self, &rbcpf->content, c);
    }
    content = form_string_snapshot(c, strings);
  }

  name = form_string_snapshot(rbcpf->name, strings);
  if (is_file) {
    if (content != NULL) {
      if (NIL_P(rbcpf->remote_file)) {
        rb_raise(eCurlErrInvalidPostField, "Cannot post file upload field with no filename");
      }
    } else if (!NIL_P(rbcpf->local_file)) {
      local = form_string_snapshot(rbcpf->local_file, strings);
      if (NIL_P(rbcpf->remote_file)) CURB_OBJ_WRITE(self, &rbcpf->remote_file, rbcpf->local_file);
    } else {
      rb_raise(eCurlErrInvalidPostField, "Cannot post file upload field with no data");
    }
    remote = form_string_snapshot(rbcpf->remote_file, strings);
  } else if (content == NULL) {
    rb_raise(eCurlErrInvalidPostField, "Cannot post content field with no data");
  }
  if (!NIL_P(rbcpf->content_type)) {
    type = form_string_snapshot(rbcpf->content_type, strings);
  }

  /* libcurl copies metadata but borrows the private payload for the request.
   * This avoids a second form-owned copy of ordinary field contents. */
  form[n].option = CURLFORM_COPYNAME;
  form[n++].value = name->data;
  if (is_file) {
    form[n].option = content == NULL ? CURLFORM_FILE : CURLFORM_BUFFER;
    form[n++].value = (content == NULL ? local : remote)->data;
    if (content == NULL) {
      form[n].option = CURLFORM_FILENAME;
      form[n++].value = remote->data;
    }
  }
  if (type != NULL) {
    form[n].option = CURLFORM_CONTENTTYPE;
    form[n++].value = type->data;
  }
  form[n].option = CURLFORM_END;
  form[n].value = NULL;

  if (content == NULL) {
    result = curl_formadd(first, last, CURLFORM_ARRAY, form, CURLFORM_END);
  } else {
    result = curl_formadd(first, last, CURLFORM_ARRAY, form,
                         is_file ? CURLFORM_BUFFERPTR : CURLFORM_PTRCONTENTS,
                         content->data,
                         is_file ? CURLFORM_BUFFERLENGTH : CURLFORM_CONTENTSLENGTH,
                         content->length, CURLFORM_END);
  }

  /* Metadata was copied by curl_formadd. Retain only the payload, if any,
   * which was the first snapshot allocated for this field. */
  free_form_strings_until(strings, content ? content : previous_strings);

  if (result != 0) {
    const char *reason = NULL;
    
    switch (result) {
      case CURL_FORMADD_MEMORY:
        reason = "Memory allocation failed";
        break;
      case CURL_FORMADD_OPTION_TWICE:
        reason = "Duplicate option";
        break;
      case CURL_FORMADD_NULL:
        reason = "Unexpected NULL string";
        break;
      case CURL_FORMADD_UNKNOWN_OPTION:
        reason = "Unknown option";
        break;
      case CURL_FORMADD_INCOMPLETE:
        reason = "Incomplete form data";
        break;
      case CURL_FORMADD_ILLEGAL_ARRAY:
        reason = "Illegal array [BINDING BUG]";
        break;
      case CURL_FORMADD_DISABLED:
        reason = "Installed libcurl cannot support requested feature(s)";
        break;
      default:
        reason = "Unknown error";        
    }
    
    rb_raise(eCurlErrInvalidPostField, "Failed to add field (%s)", reason);
  }
}


/* ================== MARK/FREE FUNC ==================*/
static void curl_postfield_mark(void *ptr) {
  ruby_curl_postfield *rbcpf = (ruby_curl_postfield *)ptr;
  if (rbcpf) {
    CURB_GC_MARK_MOVABLE(rbcpf->name);
    CURB_GC_MARK_MOVABLE(rbcpf->content);
    CURB_GC_MARK_MOVABLE(rbcpf->content_type);
    CURB_GC_MARK_MOVABLE(rbcpf->content_proc);
    CURB_GC_MARK_MOVABLE(rbcpf->local_file);
    CURB_GC_MARK_MOVABLE(rbcpf->remote_file);
    CURB_GC_MARK_MOVABLE(rbcpf->buffer_str);
  }
}

#ifdef HAVE_RB_GC_LOCATION
static void curl_postfield_compact(void *ptr) {
  ruby_curl_postfield *rbcpf = (ruby_curl_postfield *)ptr;
  if (rbcpf) {
    rbcpf->name = CURB_GC_LOCATION(rbcpf->name);
    rbcpf->content = CURB_GC_LOCATION(rbcpf->content);
    rbcpf->content_type = CURB_GC_LOCATION(rbcpf->content_type);
    rbcpf->content_proc = CURB_GC_LOCATION(rbcpf->content_proc);
    rbcpf->local_file = CURB_GC_LOCATION(rbcpf->local_file);
    rbcpf->remote_file = CURB_GC_LOCATION(rbcpf->remote_file);
    rbcpf->buffer_str = CURB_GC_LOCATION(rbcpf->buffer_str);
  }
}
#endif

static size_t curl_postfield_memsize(const void *ptr) {
  (void)ptr;
  return sizeof(ruby_curl_postfield);
}

const rb_data_type_t ruby_curl_postfield_data_type = {
  "Curl::PostField",
  {
    curl_postfield_mark,
    RUBY_TYPED_DEFAULT_FREE,
    curl_postfield_memsize,
#ifdef RUBY_TYPED_FREE_IMMEDIATELY
#  ifdef HAVE_RB_GC_LOCATION
    curl_postfield_compact,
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


/* ================= ALLOC METHODS ====================*/

/*
 * call-seq:
 *   Curl::PostField.content(name, content) => #<Curl::PostField...>
 *   Curl::PostField.content(name, content, content_type = nil) => #<Curl::PostField...>
 *   Curl::PostField.content(name, content_type = nil) { |field| ... } => #<Curl::PostField...>
 * 
 * Create a new Curl::PostField, supplying the field name, content,
 * and, optionally, Content-type (curl will attempt to determine this if
 * not specified).
 * 
 * The block form allows a block to supply the content for this field, called
 * during the perform. The block should return a ruby string with the field
 * data.
 */
static VALUE ruby_curl_postfield_new_content(int argc, VALUE *argv, VALUE klass) {
  VALUE self;
  ruby_curl_postfield *rbcpf;
  VALUE name = Qnil, content = Qnil, content_type = Qnil, content_proc = Qnil;

  // wierdness - we actually require two args, unless a block is provided, but
  // we have to work that out below.
  rb_scan_args(argc, argv, "12&", &name, &content, &content_type, &content_proc);

  // special handling if theres a block, second arg is actually content_type
  if (content_proc != Qnil) {
    if (content != Qnil) {
      // we were given a content-type
      content_type = content;
      content = Qnil;
    } else {
      // default content type      
      content_type = Qnil;
    }
  } else {
    // no block, so make sure content was provided    
    if (content == Qnil) {
      rb_raise(rb_eArgError, "Incorrect number of arguments (expected 2 or 3)");
    }    
  }

  self = TypedData_Make_Struct(klass, ruby_curl_postfield, &ruby_curl_postfield_data_type, rbcpf);
  rbcpf->name = Qnil;
  rbcpf->content = Qnil;
  rbcpf->content_type = Qnil;
  rbcpf->content_proc = Qnil;
  rbcpf->local_file = Qnil;
  rbcpf->remote_file = Qnil;
  rbcpf->buffer_str = Qnil;

  CURB_OBJ_WRITE(self, &rbcpf->name, name);
  CURB_OBJ_WRITE(self, &rbcpf->content, content);
  CURB_OBJ_WRITE(self, &rbcpf->content_type, content_type);
  CURB_OBJ_WRITE(self, &rbcpf->content_proc, content_proc);
 
  return self;
}

/*
 * call-seq:
 *   Curl::PostField.file(name, local_file_name) => #<Curl::PostField...>
 *   Curl::PostField.file(name, local_file_name, remote_file_name = local_file_name) => #<Curl::PostField...>
 *   Curl::PostField.file(name, remote_file_name) { |field| ... } => #<Curl::PostField...>
 * 
 * Create a new Curl::PostField for a file upload field, supplying the local filename
 * to read from, and optionally the remote filename (defaults to the local name).
 * 
 * The block form allows a block to supply the content for this field, called
 * during the perform. The block should return a ruby string with the field
 * data.
 */
static VALUE ruby_curl_postfield_new_file(int argc, VALUE *argv, VALUE klass) {
  // TODO needs to handle content-type too
  VALUE self;
  ruby_curl_postfield *rbcpf;
  VALUE name = Qnil, local_file = Qnil, remote_file = Qnil, content_proc = Qnil;

  rb_scan_args(argc, argv, "21&", &name, &local_file, &remote_file, &content_proc);

  // special handling if theres a block, second arg is actually remote name.
  if (content_proc != Qnil) {
    if (local_file != Qnil) {
      // we were given a local file
      if (remote_file == Qnil) {
        // we weren't given a remote, so local is actually remote
        // (correct block call form)
        remote_file = local_file;
      }
 
      // Shouldn't get a local file, so can ignore it.
      local_file = Qnil;
    }
  } else {
    if (remote_file == Qnil) {
      remote_file = local_file;
    }
  }

  self = TypedData_Make_Struct(klass, ruby_curl_postfield, &ruby_curl_postfield_data_type, rbcpf);
  rbcpf->name = Qnil;
  rbcpf->content = Qnil;
  rbcpf->content_type = Qnil;
  rbcpf->content_proc = Qnil;
  rbcpf->local_file = Qnil;
  rbcpf->remote_file = Qnil;
  rbcpf->buffer_str = Qnil;

  CURB_OBJ_WRITE(self, &rbcpf->name, name);
  CURB_OBJ_WRITE(self, &rbcpf->local_file, local_file);
  CURB_OBJ_WRITE(self, &rbcpf->remote_file, remote_file);
  CURB_OBJ_WRITE(self, &rbcpf->content_proc, content_proc);
 
  return self;
}

/* ================= ATTRIBUTES ====================*/

/*
 * call-seq:
 *   field.name = "name"                            => "name"
 * 
 * Set the POST field name for this PostField.
 */
static VALUE ruby_curl_postfield_name_set(VALUE self, VALUE name) {
  CURB_OBJECT_SETTER(ruby_curl_postfield, name);
}

/*
 * call-seq:
 *   field.name                                       => "name"
 * 
 * Obtain the POST field name for this PostField.
 */ 
static VALUE ruby_curl_postfield_name_get(VALUE self) {
  CURB_OBJECT_GETTER(ruby_curl_postfield, name);
}

/*
 * call-seq:
 *   field.content = "content"                        => "content"
 * 
 * Set the POST field content for this PostField. Ignored when a 
 * content_proc is supplied via either +Curl::PostField.file+ or 
 * +set_content_proc+.
 */
static VALUE ruby_curl_postfield_content_set(VALUE self, VALUE content) {
  CURB_OBJECT_SETTER(ruby_curl_postfield, content);
}

/*
 * call-seq:
 *   field.content                                    => "content"
 * 
 * Obtain the POST field content for this PostField.
 */ 
static VALUE ruby_curl_postfield_content_get(VALUE self) {
  CURB_OBJECT_GETTER(ruby_curl_postfield, content);
}

/*
 * call-seq:
 *   field.content_type = "content_type"              => "content_type"
 * 
 * Set the POST field Content-type for this PostField.
 */
static VALUE ruby_curl_postfield_content_type_set(VALUE self, VALUE content_type) {
  CURB_OBJECT_SETTER(ruby_curl_postfield, content_type);
}

/*
 * call-seq:
 *   field.content_type                               => "content_type"
 * 
 * Get the POST field Content-type for this PostField.
 */ 
static VALUE ruby_curl_postfield_content_type_get(VALUE self) {
  CURB_OBJECT_GETTER(ruby_curl_postfield, content_type);
}

/*
 * call-seq:
 *   field.local_file = "filename"                    => "filename"
 * 
 * Set the POST field local filename for this PostField (when performing
 * a file upload). Ignored when a content_proc is supplied via either 
 * +Curl::PostField.file+ or +set_content_proc+.
 */
static VALUE ruby_curl_postfield_local_file_set(VALUE self, VALUE local_file) {
  CURB_OBJECT_SETTER(ruby_curl_postfield, local_file);
}

/*
 * call-seq:
 *   field.local_file                                 => "filename"
 * 
 * Get the POST field local filename for this PostField (when performing
 * a file upload). 
 */ 
static VALUE ruby_curl_postfield_local_file_get(VALUE self) {
  CURB_OBJECT_GETTER(ruby_curl_postfield, local_file);
}

/*
 * call-seq:
 *   field.remote_file = "filename"                   => "filename"
 * 
 * Set the POST field remote filename for this PostField (when performing
 * a file upload). If no remote filename is provided, and no content_proc
 * is supplied, the local filename is used. If no remote filename is 
 * specified when a content_proc is used, an exception will be raised 
 * during the perform. 
 */
static VALUE ruby_curl_postfield_remote_file_set(VALUE self, VALUE remote_file) {
  CURB_OBJECT_SETTER(ruby_curl_postfield, remote_file);
}

/*
 * call-seq:
 *   field.local_file                                 => "filename"
 * 
 * Get the POST field remote filename for this PostField (when performing
 * a file upload).
 */ 
static VALUE ruby_curl_postfield_remote_file_get(VALUE self) {
  CURB_OBJECT_GETTER(ruby_curl_postfield, remote_file);
}

/*
 * call-seq:
 *   field.set_content_proc { |field| ... }           => <old proc>
 * 
 * Set a content proc for this field. This proc will be called during the
 * perform to supply the content for this field, overriding any setting
 * of +content+ or +local_file+.
 */
static VALUE ruby_curl_postfield_content_proc_set(int argc, VALUE *argv, VALUE self) {
  CURB_HANDLER_PROC_SETTER(ruby_curl_postfield, content_proc);
}

/* RFC 3986 unreserved characters (matching libcurl's curl_easy_escape):
 * ALPHA / DIGIT / "-" / "." / "_" / "~" */
static int postfield_is_unreserved(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ||
         (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') ||
         c == '-' || c == '.' || c == '_' || c == '~';
}

static size_t postfield_escaped_length(const unsigned char *ptr, long len) {
  size_t out = 0;
  long i;
  for (i = 0; i < len; i++) {
    out += postfield_is_unreserved(ptr[i]) ? 1 : 3;
  }
  return out;
}

static char *postfield_write_escaped(char *dst, const unsigned char *src, long len) {
  static const char hex[] = "0123456789ABCDEF";
  long i;
  for (i = 0; i < len; i++) {
    unsigned char c = src[i];
    if (postfield_is_unreserved(c)) {
      *dst++ = (char)c;
    } else {
      *dst++ = '%';
      *dst++ = hex[c >> 4];
      *dst++ = hex[c & 0x0F];
    }
  }
  return dst;
}

/*
 * call-seq:
 *   field.to_str                                     => "name=value"
 *   field.to_s                                       => "name=value"
 * 
 * Obtain a String representation of this PostField in url-encoded 
 * format. This is used to construct the post data for non-multipart
 * POSTs.
 * 
 * Only content fields may be converted to strings.
 */
static VALUE ruby_curl_postfield_to_str(VALUE self) {
  ruby_curl_postfield *rbcpf;
  VALUE name = Qnil;
  VALUE name_utf8, content_utf8, result;
  long name_len, content_len;
  size_t escaped_name_len, escaped_content_len, total_len;
  char *dst;

  TypedData_Get_Struct(self, ruby_curl_postfield, &ruby_curl_postfield_data_type, rbcpf);

  if (rbcpf->name != Qnil) {
    name = rbcpf->name;
    if (TYPE(name) != T_STRING) {
      if (rb_respond_to(name, idToS))
        /* rb_obj_as_string always yields a String, even if #to_s misbehaves
         * and returns a non-String; a raw rb_funcall result could later be
         * handed to RSTRING_PTR/RSTRING_LEN and crash. */
        name = rb_obj_as_string(name);
      else
        name = Qnil;
    }
  }
  if (name == Qnil) {
    rb_raise(eCurlErrInvalidPostField,
             "Cannot convert unnamed field to string %s:%d, make sure your field name responds_to :to_s",
             __FILE__, __LINE__);
  }
  /* Force field name to UTF-8 before escaping */
  name_utf8 = rb_str_export_to_enc(name, rb_utf8_encoding());

  VALUE tmpcontent = Qnil;
  if (rbcpf->content_proc != Qnil) {
    tmpcontent = rb_funcall(rbcpf->content_proc, idCall, 1, self);
  } else if (rbcpf->content != Qnil) {
    tmpcontent = rbcpf->content;
  } else if (rbcpf->local_file != Qnil) {
    tmpcontent = rbcpf->local_file;
  } else if (rbcpf->remote_file != Qnil) {
    tmpcontent = rbcpf->remote_file;
  } else {
    tmpcontent = Qnil;
  }
  if (NIL_P(tmpcontent)) {
    content_utf8 = Qnil;
    content_len = 0;
  } else {
    if (TYPE(tmpcontent) != T_STRING) {
      if (rb_respond_to(tmpcontent, idToS))
        /* rb_obj_as_string always yields a String, even if #to_s misbehaves */
        tmpcontent = rb_obj_as_string(tmpcontent);
      else
        rb_raise(rb_eRuntimeError,
                 "postfield(%"PRIsVALUE") is not a string and does not respond_to to_s",
                 name);
    }
    /* Force content to UTF-8 before escaping */
    content_utf8 = rb_str_export_to_enc(tmpcontent, rb_utf8_encoding());
    content_len = RSTRING_LEN(content_utf8);
  }

  name_len = RSTRING_LEN(name_utf8);
  escaped_name_len = postfield_escaped_length((const unsigned char *)RSTRING_PTR(name_utf8), name_len);
  escaped_content_len = content_len > 0
    ? postfield_escaped_length((const unsigned char *)RSTRING_PTR(content_utf8), content_len)
    : 0;

  if (escaped_name_len > (size_t)LONG_MAX - 1 ||
      escaped_content_len > (size_t)LONG_MAX - 1 - escaped_name_len) {
    rb_raise(rb_eRangeError, "URL-encoded PostField is too large for a Ruby String");
  }
  total_len = escaped_name_len + 1 + escaped_content_len;

  result = rb_str_new(NULL, (long)total_len);
  dst = RSTRING_PTR(result);
  dst = postfield_write_escaped(dst, (const unsigned char *)RSTRING_PTR(name_utf8), name_len);
  *dst++ = '=';
  if (content_len > 0) {
    postfield_write_escaped(dst, (const unsigned char *)RSTRING_PTR(content_utf8), content_len);
  }

  RB_GC_GUARD(name_utf8);
  RB_GC_GUARD(content_utf8);
  return result;
}


/* =================== INIT LIB =====================*/
void init_curb_postfield() {
  VALUE sc;

  idCall = rb_intern("call");
  idToS = rb_intern("to_s");
  
  cCurlPostField = rb_define_class_under(mCurl, "PostField", rb_cObject);

  rb_undef_alloc_func(cCurlPostField);

  /* Class methods */
  rb_define_singleton_method(cCurlPostField, "content", ruby_curl_postfield_new_content, -1);
  rb_define_singleton_method(cCurlPostField, "file", ruby_curl_postfield_new_file, -1);
  
  sc = rb_singleton_class(cCurlPostField);
  rb_undef(sc, rb_intern("new"));
  
  rb_define_method(cCurlPostField, "name=", ruby_curl_postfield_name_set, 1);
  rb_define_method(cCurlPostField, "name", ruby_curl_postfield_name_get, 0);  
  rb_define_method(cCurlPostField, "content=", ruby_curl_postfield_content_set, 1);
  rb_define_method(cCurlPostField, "content", ruby_curl_postfield_content_get, 0);  
  rb_define_method(cCurlPostField, "content_type=", ruby_curl_postfield_content_type_set, 1);
  rb_define_method(cCurlPostField, "content_type", ruby_curl_postfield_content_type_get, 0);  
  rb_define_method(cCurlPostField, "local_file=", ruby_curl_postfield_local_file_set, 1);
  rb_define_method(cCurlPostField, "local_file", ruby_curl_postfield_local_file_get, 0);  
  rb_define_method(cCurlPostField, "remote_file=", ruby_curl_postfield_remote_file_set, 1);
  rb_define_method(cCurlPostField, "remote_file", ruby_curl_postfield_remote_file_get, 0);  
  
  rb_define_method(cCurlPostField, "set_content_proc", ruby_curl_postfield_content_proc_set, -1);  

  rb_define_method(cCurlPostField, "to_str", ruby_curl_postfield_to_str, 0);  
  rb_define_alias(cCurlPostField, "to_s", "to_str");
}
