/*
 *
 * Copyright 2015 gRPC authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */

/**
 * class CallCredentials
 * @see https://github.com/grpc/grpc/tree/master/src/php/ext/grpc/call_credentials.c
 */

#include "call_credentials.h"

#include <ext/spl/spl_exceptions.h>
#include <zend_exceptions.h>

#include <grpc/support/log.h>
#include <grpc/support/string_util.h>
#include <grpc/support/alloc.h>

#include "call.h"

static int plugin_run_metadata(void *ptr, grpc_auth_metadata_context context,
                               grpc_metadata *creds_md, size_t *num_creds_md,
                               grpc_status_code *status,
                               const char **error_details);

#ifdef PHP_GRPC_ZTS_PLUGIN
#include <grpc/support/sync.h>

typedef struct plugin_request {
  struct plugin_request *next;
  plugin_state *state;
  /* A null callback marks a deferred owner-thread release. */
  grpc_credentials_plugin_metadata_cb cb;
  void *user_data;
  char *service_url;
  char *method_name;
} plugin_request;

typedef struct plugin_owner {
  struct plugin_owner *next;
  uint64_t generation;
} plugin_owner;

/* Core may retain credentials across requests on the same PHP thread, so
 * generations distinguish the original owner from a later request. */
/* Never run PHP or core callbacks while holding plugin_mu. */
static gpr_mu plugin_mu;
static plugin_request *plugin_queue;
static plugin_owner *plugin_owners;
static uint64_t plugin_generation;
static bool plugin_stopped;
static ZEND_EXT_TLS uint64_t owner_generation;
static ZEND_EXT_TLS unsigned int plugin_count;
static ZEND_EXT_TLS bool pending_bailout;
static ZEND_EXT_TLS zend_object *pending_exception;
static ZEND_EXT_TLS unsigned int plugin_wait_depth;
static ZEND_EXT_TLS unsigned int plugin_service_depth;

static void plugin_capture_exception(void) {
  while (EG(exception)) {
    zend_object *exception = EG(exception);
    EG(exception) = NULL;
    if (!pending_exception) {
      pending_exception = exception;
    } else if (!pending_bailout) {
      zend_try {
        OBJ_RELEASE(exception);
      } zend_catch {
        pending_bailout = true;
      } zend_end_try();
    }
  }
}

static bool plugin_generation_open(uint64_t generation) {
  for (plugin_owner *owner = plugin_owners; owner; owner = owner->next) {
    if (owner->generation == generation) return true;
  }
  return false;
}

static void plugin_free_state(plugin_state *state, bool release_callable) {
  zval callable;
  zend_object *object = NULL;
  if (owner_generation && state->generation == owner_generation) --plugin_count;
  if (release_callable) {
    callable = state->fci->function_name;
    object = state->fci_cache->object;
  }
  free(state->fci);
  free(state->fci_cache);
  free(state);
  if (release_callable) {
    if (object) OBJ_RELEASE(object);
    zval_ptr_dtor(&callable);
  }
}

static void plugin_finish_requests(plugin_request *request) {
  while (request) {
    plugin_request *next = request->next;
    if (request->cb) {
      request->cb(request->user_data, NULL, 0, GRPC_STATUS_UNAVAILABLE,
                  "PHP plugin owner is unavailable");
      free(request->service_url);
      free(request->method_name);
    } else {
      /* The owner's request heap may already be gone. */
      plugin_free_state(request->state, false);
    }
    free(request);
    request = next;
  }
}

static plugin_request *plugin_detach(uint64_t generation, bool all,
                                     bool releases_only) {
  plugin_request *detached = NULL;
  plugin_request **cursor = &plugin_queue;
  while (*cursor) {
    plugin_request *item = *cursor;
    if ((all || item->state->generation == generation) &&
        (!releases_only || !item->cb)) {
      *cursor = item->next;
      item->next = detached;
      detached = item;
    } else {
      cursor = &item->next;
    }
  }
  return detached;
}

void grpc_php_plugin_init(void) {
  /* Core credential destructors can run after shutdown, so never destroy it. */
  gpr_mu_init(&plugin_mu);
  plugin_stopped = false;
}

bool grpc_php_plugin_active(void) {
  return owner_generation && (pending_bailout || plugin_count != 0);
}

void grpc_php_plugin_wait_begin(void) { ++plugin_wait_depth; }

void grpc_php_plugin_wait_end(void) {
  --plugin_wait_depth;
  /* Batch pointers live on the caller's stack until the event arrives. */
  if (pending_bailout) {
    pending_bailout = false;
    pending_exception = NULL;
    zend_bailout();
  }
  if (pending_exception) {
    zend_object *exception = pending_exception;
    pending_exception = NULL;
    zend_throw_exception_internal(exception);
  }
}

void grpc_php_plugin_request_shutdown(void) {
  plugin_count = 0;
  pending_bailout = false;
  pending_exception = NULL;
  plugin_wait_depth = 0;
  plugin_service_depth = 0;
  if (!owner_generation) return;
  gpr_mu_lock(&plugin_mu);
  uint64_t generation = owner_generation;
  owner_generation = 0;
  plugin_owner **cursor = &plugin_owners;
  while (*cursor && (*cursor)->generation != generation)
    cursor = &(*cursor)->next;
  if (*cursor) {
    plugin_owner *owner = *cursor;
    *cursor = owner->next;
    free(owner);
  }
  plugin_request *requests = plugin_detach(generation, false, false);
  gpr_mu_unlock(&plugin_mu);
  plugin_finish_requests(requests);
}

void grpc_php_plugin_shutdown(void) {
  gpr_mu_lock(&plugin_mu);
  plugin_stopped = true;
  plugin_request *requests = plugin_detach(0, true, false);
  while (plugin_owners) {
    plugin_owner *owner = plugin_owners;
    plugin_owners = owner->next;
    free(owner);
  }
  owner_generation = 0;
  gpr_mu_unlock(&plugin_mu);
  plugin_finish_requests(requests);
}

static void plugin_service(bool releases_only) {
  if (!owner_generation) return;
  ++plugin_service_depth;
  for (;;) {
    gpr_mu_lock(&plugin_mu);
    plugin_request *requests =
        plugin_detach(owner_generation, false, releases_only);
    gpr_mu_unlock(&plugin_mu);
    if (!requests) break;
    plugin_request *releases = NULL;
    while (requests) {
      plugin_request *request = requests;
      requests = request->next;
      if (!request->cb) {
        request->next = releases;
        releases = request;
        continue;
      }
      grpc_auth_metadata_context context = {0};
      context.service_url = request->service_url;
      context.method_name = request->method_name;
      grpc_metadata metadata[GRPC_METADATA_CREDENTIALS_PLUGIN_SYNC_MAX];
      size_t count = 0;
      grpc_status_code status = GRPC_STATUS_UNAVAILABLE;
      const char *details = NULL;
      if (!pending_bailout) {
        zend_try {
          plugin_run_metadata(request->state, context, metadata,
                              &count, &status, &details);
        } zend_catch {
          pending_bailout = true;
          count = 0;
          status = GRPC_STATUS_UNAVAILABLE;
          details = NULL;
        } zend_end_try();
        if (EG(exception)) {
          plugin_capture_exception();
          status = GRPC_STATUS_UNAVAILABLE;
        }
      }
      /* Same-thread completion must follow the return from get_metadata. */
      request->cb(request->user_data, metadata, count, status,
                  details ? details : "PHP plugin callback failed");
      for (size_t i = 0; i < count; ++i) {
        grpc_slice_unref(metadata[i].key);
        grpc_slice_unref(metadata[i].value);
      }
      gpr_free((void *)details);
      free(request->service_url);
      free(request->method_name);
      free(request);
    }
    /* The callable belongs to the owner thread's PHP request heap. */
    while (releases) {
      plugin_request *request = releases;
      releases = request->next;
      plugin_state *state = request->state;
      free(request);
      if (pending_bailout) {
        plugin_free_state(state, false);
      } else {
        zend_try {
          plugin_free_state(state, true);
        } zend_catch {
          pending_bailout = true;
        } zend_end_try();
        if (!releases_only) plugin_capture_exception();
      }
    }
  }
  --plugin_service_depth;
}

void grpc_php_plugin_service(void) { plugin_service(false); }
#endif

zend_class_entry *grpc_ce_call_credentials;
PHP_GRPC_DECLARE_OBJECT_HANDLER(call_credentials_ce_handlers)

/* Frees and destroys an instance of wrapped_grpc_call_credentials */
PHP_GRPC_FREE_WRAPPED_FUNC_START(wrapped_grpc_call_credentials)
  if (p->wrapped != NULL) {
    grpc_call_credentials_release(p->wrapped);
#ifdef PHP_GRPC_ZTS_PLUGIN
    if (!plugin_service_depth) {
      plugin_service(true);
      if (!plugin_wait_depth && (pending_bailout || pending_exception)) {
        grpc_php_plugin_wait_begin();
        grpc_php_plugin_wait_end();
      }
    }
#endif
  }
PHP_GRPC_FREE_WRAPPED_FUNC_END()

/* Initializes an instance of wrapped_grpc_call_credentials to be
 * associated with an object of a class specified by class_type */
php_grpc_zend_object create_wrapped_grpc_call_credentials(
    zend_class_entry *class_type TSRMLS_DC) {
  PHP_GRPC_ALLOC_CLASS_OBJECT(wrapped_grpc_call_credentials);
  zend_object_std_init(&intern->std, class_type TSRMLS_CC);
  object_properties_init(&intern->std, class_type);
  PHP_GRPC_FREE_CLASS_OBJECT(wrapped_grpc_call_credentials,
                             call_credentials_ce_handlers);
}

zval *grpc_php_wrap_call_credentials(grpc_call_credentials
                                     *wrapped TSRMLS_DC) {
  zval *credentials_object;
  PHP_GRPC_MAKE_STD_ZVAL(credentials_object);
  object_init_ex(credentials_object, grpc_ce_call_credentials);
  wrapped_grpc_call_credentials *credentials =
    PHP_GRPC_GET_WRAPPED_OBJECT(wrapped_grpc_call_credentials,
                                credentials_object);
  credentials->wrapped = wrapped;
  return credentials_object;
}

/**
 * Create composite credentials from two existing credentials.
 * @param CallCredentials $cred1_obj The first credential
 * @param CallCredentials $cred2_obj The second credential
 * @return CallCredentials The new composite credentials object
 */
PHP_METHOD(CallCredentials, createComposite) {
  zval *cred1_obj;
  zval *cred2_obj;

  /* "OO" == 2 Objects */
  if (zend_parse_parameters(ZEND_NUM_ARGS() TSRMLS_CC, "OO", &cred1_obj,
                            grpc_ce_call_credentials, &cred2_obj,
                            grpc_ce_call_credentials) == FAILURE) {
    zend_throw_exception(spl_ce_InvalidArgumentException,
                         "createComposite expects 2 CallCredentials",
                         1 TSRMLS_CC);
    return;
  }
  wrapped_grpc_call_credentials *cred1 =
    PHP_GRPC_GET_WRAPPED_OBJECT(wrapped_grpc_call_credentials, cred1_obj);
  wrapped_grpc_call_credentials *cred2 =
    PHP_GRPC_GET_WRAPPED_OBJECT(wrapped_grpc_call_credentials, cred2_obj);
  grpc_call_credentials *creds =
    grpc_composite_call_credentials_create(cred1->wrapped, cred2->wrapped,
                                           NULL);
  zval *creds_object = grpc_php_wrap_call_credentials(creds TSRMLS_CC);
  RETURN_DESTROY_ZVAL(creds_object);
}

/**
 * Create a call credentials object from the plugin API
 * @param function $fci The callback function
 * @return CallCredentials The new call credentials object
 */
PHP_METHOD(CallCredentials, createFromPlugin) {
  zend_fcall_info *fci;
  zend_fcall_info_cache *fci_cache;

  fci = (zend_fcall_info *)malloc(sizeof(zend_fcall_info));
  fci_cache = (zend_fcall_info_cache *)malloc(sizeof(zend_fcall_info_cache));
  memset(fci, 0, sizeof(zend_fcall_info));
  memset(fci_cache, 0, sizeof(zend_fcall_info_cache));

  /* "f" == 1 function */
  if (zend_parse_parameters(ZEND_NUM_ARGS() TSRMLS_CC, "f*", fci, fci_cache,
                            fci->params, fci->param_count) == FAILURE) {
    zend_throw_exception(spl_ce_InvalidArgumentException,
                         "createFromPlugin expects 1 callback", 1 TSRMLS_CC);
    free(fci);
    free(fci_cache);
    return;
  }

  plugin_state *state;
  state = (plugin_state *)malloc(sizeof(plugin_state));
  memset(state, 0, sizeof(plugin_state));

  /* save the user provided PHP callback function */
  state->fci = fci;
  state->fci_cache = fci_cache;

#ifdef PHP_GRPC_ZTS_PLUGIN
  /* Core may outlive the PHP credentials object that supplied the callable. */
  Z_TRY_ADDREF(fci->function_name);
  if (fci_cache->object) GC_ADDREF(fci_cache->object);
  gpr_mu_lock(&plugin_mu);
  if (!owner_generation) {
    plugin_owner *owner = malloc(sizeof(*owner));
    if (!owner) abort();
    owner_generation = ++plugin_generation;
    owner->generation = owner_generation;
    owner->next = plugin_owners;
    plugin_owners = owner;
  }
  state->generation = owner_generation;
  ++plugin_count;
  gpr_mu_unlock(&plugin_mu);
#endif

  grpc_metadata_credentials_plugin plugin = {0};
  plugin.get_metadata = plugin_get_metadata;
  plugin.destroy = plugin_destroy_state;
  plugin.state = (void *)state;
  plugin.type = "";
  // TODO(yihuazhang): Expose min_security_level via the PHP API so that
  // applications can decide what minimum security level their plugins require.
  grpc_call_credentials *creds =
    grpc_metadata_credentials_create_from_plugin(plugin, GRPC_PRIVACY_AND_INTEGRITY, NULL);
  zval *creds_object = grpc_php_wrap_call_credentials(creds TSRMLS_CC);
  RETURN_DESTROY_ZVAL(creds_object);
}

/* Callback function for plugin creds API */
int plugin_get_metadata(
    void *ptr, grpc_auth_metadata_context context,
    grpc_credentials_plugin_metadata_cb cb, void *user_data,
    grpc_metadata creds_md[GRPC_METADATA_CREDENTIALS_PLUGIN_SYNC_MAX],
    size_t *num_creds_md, grpc_status_code *status,
    const char **error_details) {
#ifdef PHP_GRPC_ZTS_PLUGIN
  plugin_state *state = (plugin_state *)ptr;
  {
    plugin_request *request = malloc(sizeof(*request));
    if (request) {
      request->state = state;
      request->cb = cb;
      request->user_data = user_data;
      request->service_url =
          strdup(context.service_url ? context.service_url : "");
      request->method_name =
          strdup(context.method_name ? context.method_name : "");
      if (!request->service_url || !request->method_name) {
        free(request->service_url);
        free(request->method_name);
        free(request);
        request = NULL;
      }
    }
    gpr_mu_lock(&plugin_mu);
    bool open = !plugin_stopped && plugin_generation_open(state->generation);
    if (open && request) {
      request->next = plugin_queue;
      plugin_queue = request;
    }
    gpr_mu_unlock(&plugin_mu);
    if (open && request) return 0;
    if (request) {
      free(request->service_url);
      free(request->method_name);
      free(request);
    }
    *num_creds_md = 0;
    *status = GRPC_STATUS_UNAVAILABLE;
    *error_details = gpr_strdup("PHP plugin owner is unavailable");
    return 1;
  }
#endif
  return plugin_run_metadata(ptr, context, creds_md, num_creds_md, status,
                             error_details);
}

static int plugin_run_metadata(void *ptr, grpc_auth_metadata_context context,
                               grpc_metadata *creds_md, size_t *num_creds_md,
                               grpc_status_code *status,
                               const char **error_details) {
  plugin_state *state = (plugin_state *)ptr;
  TSRMLS_FETCH();

  /* prepare to call the user callback function with info from the
   * grpc_auth_metadata_context */
  zval *arg;
  PHP_GRPC_MAKE_STD_ZVAL(arg);
  object_init(arg);
  php_grpc_add_property_string(arg, "service_url", context.service_url, true);
  php_grpc_add_property_string(arg, "method_name", context.method_name, true);
  zval *retval = NULL;
  PHP_GRPC_MAKE_STD_ZVAL(retval);
#ifdef PHP_GRPC_ZTS_PLUGIN
  ZVAL_UNDEF(retval);
  zend_fcall_info fci = *state->fci;
  zend_fcall_info_cache fci_cache = *state->fci_cache;
  fci.params = arg;
  fci.retval = retval;
  fci.param_count = 1;
#else
  state->fci->params = arg;
  state->fci->retval = retval;
  state->fci->param_count = 1;
#endif

  PHP_GRPC_DELREF(arg);

  /* call the user callback function */
#ifdef PHP_GRPC_ZTS_PLUGIN
  zend_call_function(&fci, &fci_cache);
#else
  PHP_GRPC_CALL_FUNCTION(state->fci, state->fci_cache);
#endif

  *num_creds_md = 0;
  *status = GRPC_STATUS_OK;
  *error_details = NULL;

#ifdef PHP_GRPC_ZTS_PLUGIN
  if (EG(exception)) {
    *status = GRPC_STATUS_UNAVAILABLE;
    zval_ptr_dtor(arg);
    zval_ptr_dtor(retval);
    PHP_GRPC_FREE_STD_ZVAL(arg);
    PHP_GRPC_FREE_STD_ZVAL(retval);
    return true;
  }
#endif

  bool should_return = false;
  grpc_metadata_array metadata;

  if (retval == NULL || Z_TYPE_P(retval) != IS_ARRAY) {
    *status = GRPC_STATUS_INVALID_ARGUMENT;
    should_return = true;  // Synchronous return.
  }
  if (!create_metadata_array(retval, &metadata)) {
    *status = GRPC_STATUS_INVALID_ARGUMENT;
    should_return = true;  // Synchronous return.
    grpc_php_metadata_array_destroy_including_entries(&metadata);
  }

  if (retval != NULL) {
    zval_ptr_dtor(arg);
    zval_ptr_dtor(retval);
    PHP_GRPC_FREE_STD_ZVAL(arg);
    PHP_GRPC_FREE_STD_ZVAL(retval);
  }
  if (should_return) {
    return true;
  }

  if (metadata.count > GRPC_METADATA_CREDENTIALS_PLUGIN_SYNC_MAX) {
    *status = GRPC_STATUS_INTERNAL;
    *error_details = gpr_strdup(
        "PHP plugin credentials returned too many metadata entries");
    for (size_t i = 0; i < metadata.count; i++) {
      grpc_slice_unref(metadata.metadata[i].key);
      grpc_slice_unref(metadata.metadata[i].value);
    }
  } else {
    // Return data to core.
    *num_creds_md = metadata.count;
    for (size_t i = 0; i < metadata.count; ++i) {
      creds_md[i] = metadata.metadata[i];
    }
  }

  grpc_metadata_array_destroy(&metadata);
  return true;  // Synchronous return.
}

/* Cleanup function for plugin creds API */
void plugin_destroy_state(void *ptr) {
  plugin_state *state = (plugin_state *)ptr;
#ifdef PHP_GRPC_ZTS_PLUGIN
  gpr_mu_lock(&plugin_mu);
  bool open = !plugin_stopped && plugin_generation_open(state->generation);
  if (open) {
    plugin_request *request = malloc(sizeof(*request));
    if (!request) abort();
    memset(request, 0, sizeof(*request));
    request->state = state;
    request->next = plugin_queue;
    plugin_queue = request;
  }
  gpr_mu_unlock(&plugin_mu);
  /* The request heap may already be gone, so abandon its callable. */
  if (!open) plugin_free_state(state, false);
#else
  free(state->fci);
  free(state->fci_cache);
  free(state);
#endif
}

ZEND_BEGIN_ARG_INFO_EX(arginfo_createComposite, 0, 0, 2)
  ZEND_ARG_INFO(0, creds1)
  ZEND_ARG_INFO(0, creds2)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_createFromPlugin, 0, 0, 1)
  ZEND_ARG_INFO(0, callback)
ZEND_END_ARG_INFO()

static zend_function_entry call_credentials_methods[] = {
  PHP_ME(CallCredentials, createComposite, arginfo_createComposite,
         ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
  PHP_ME(CallCredentials, createFromPlugin, arginfo_createFromPlugin,
         ZEND_ACC_PUBLIC | ZEND_ACC_STATIC)
  PHP_FE_END
};

void grpc_init_call_credentials(TSRMLS_D) {
  zend_class_entry ce;
  INIT_CLASS_ENTRY(ce, "Grpc\\CallCredentials", call_credentials_methods);
  ce.create_object = create_wrapped_grpc_call_credentials;
  grpc_ce_call_credentials = zend_register_internal_class(&ce TSRMLS_CC);
  PHP_GRPC_INIT_HANDLER(wrapped_grpc_call_credentials,
                        call_credentials_ce_handlers);
}
