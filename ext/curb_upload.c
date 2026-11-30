/* curb_upload.c - Curl upload handle
 * Copyright (c)2009 Todd A Fisher. 
 * Licensed under the Ruby License. See LICENSE for details.
 */
#include "curb_upload.h"
extern VALUE mCurl;
VALUE cCurlUpload;

#ifdef RDOC_NEVER_DEFINED
  mCurl = rb_define_module("Curl");
#endif

static void curl_upload_mark(void *ptr) {
  ruby_curl_upload *rbcu = (ruby_curl_upload *)ptr;
  if (rbcu && rbcu->stream && !NIL_P(rbcu->stream)) CURB_GC_MARK_MOVABLE(rbcu->stream);
}

#ifdef HAVE_RB_GC_LOCATION
static void curl_upload_compact(void *ptr) {
  ruby_curl_upload *rbcu = (ruby_curl_upload *)ptr;
  if (rbcu && !NIL_P(rbcu->stream)) {
    rbcu->stream = CURB_GC_LOCATION(rbcu->stream);
  }
}
#endif

static size_t curl_upload_memsize(const void *ptr) {
  (void)ptr;
  return sizeof(ruby_curl_upload);
}

const rb_data_type_t ruby_curl_upload_data_type = {
  "Curl::Upload",
  {
    curl_upload_mark,
    RUBY_TYPED_DEFAULT_FREE,
    curl_upload_memsize,
#ifdef RUBY_TYPED_FREE_IMMEDIATELY
#  ifdef HAVE_RB_GC_LOCATION
    curl_upload_compact,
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

/*
 * call-seq:
 *   internal class for sending large file uploads
 */
VALUE ruby_curl_upload_new(VALUE klass) {
  VALUE upload;
  ruby_curl_upload *rbcu;
  upload = TypedData_Make_Struct(klass, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);
  rbcu->stream = Qnil;
  rbcu->offset = 0;
  return upload;
}

/*
 * call-seq:
 *   internal class for sending large file uploads
 */
VALUE ruby_curl_upload_stream_set(VALUE self, VALUE stream) {
  ruby_curl_upload *rbcu;
  TypedData_Get_Struct(self, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);
  CURB_OBJ_WRITE(self, &rbcu->stream, stream);
  return stream;
}
/*
 * call-seq:
 *   internal class for sending large file uploads
 */
VALUE ruby_curl_upload_stream_get(VALUE self) {
  ruby_curl_upload *rbcu;
  TypedData_Get_Struct(self, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);
  return rbcu->stream;
}
/*
 * call-seq:
 *   internal class for sending large file uploads
 */
VALUE ruby_curl_upload_offset_set(VALUE self, VALUE offset) {
  ruby_curl_upload *rbcu;
  TypedData_Get_Struct(self, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);
  rbcu->offset = NUM2LONG(offset);
  return offset;
}
/*
 * call-seq:
 *   internal class for sending large file uploads
 */
VALUE ruby_curl_upload_offset_get(VALUE self) {
  ruby_curl_upload *rbcu;
  TypedData_Get_Struct(self, ruby_curl_upload, &ruby_curl_upload_data_type, rbcu);
  return LONG2NUM(rbcu->offset);
}

/* =================== INIT LIB =====================*/
void init_curb_upload() {
  cCurlUpload = rb_define_class_under(mCurl, "Upload", rb_cObject);
  rb_undef_alloc_func(cCurlUpload);
  rb_define_singleton_method(cCurlUpload, "new", ruby_curl_upload_new, 0);
  rb_define_method(cCurlUpload, "stream=", ruby_curl_upload_stream_set, 1);
  rb_define_method(cCurlUpload, "stream", ruby_curl_upload_stream_get, 0);
  rb_define_method(cCurlUpload, "offset=", ruby_curl_upload_offset_set, 1);
  rb_define_method(cCurlUpload, "offset", ruby_curl_upload_offset_get, 0);
}
