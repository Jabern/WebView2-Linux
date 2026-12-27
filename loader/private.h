/*
 * Copyright 2026 Jabern
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_WEBVIEW2LOADER_PRIVATE_H
#define __WINE_WEBVIEW2LOADER_PRIVATE_H

#include <stdarg.h>
#include <stdlib.h>

#define COBJMACROS
#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "objbase.h"
#include "oleauto.h"
#include "webview2.h"
#include "wine/list.h"
#include "wine/debug.h"

#include "wv2ipc.h"

/* How it works
 *
 * The browser engine is wv2host, a native Chromium (CEF) process that unixlib.c
 * starts for each environment. A WebView's controller makes a child window with an
 * X window of its own (winex11's native child windows), and the host shows a
 * browser in it, so Chromium draws and takes input natively. Requests go to the
 * host as messages (wv2ipc.h); its events and requests come back on a thread of
 * ours and are handled on the thread that made the controller, through a message
 * window, as WebView2 raises its events and calls its handlers on that thread. */

/* Messages */

struct msg
{
    UINT type, view, req;
    UINT count;
    const char *fields[32];
    UINT lengths[32];
    char data[];    /* the received message */
};

struct msg_writer
{
    char *buf;
    UINT size, capacity;
    BOOL failed;
};

void msg_start( struct msg_writer *w, UINT type, UINT view, UINT req );
void msg_add( struct msg_writer *w, const void *data, UINT size );
void msg_add_str( struct msg_writer *w, const char *str );
void msg_add_wstr( struct msg_writer *w, const WCHAR *str );
void msg_add_int( struct msg_writer *w, INT64 value );

WCHAR *msg_wstr( const struct msg *msg, UINT field );          /* free() it */
char *msg_str( const struct msg *msg, UINT field );            /* free() it */
INT64 msg_int( const struct msg *msg, UINT field );

/* Connection to the host */

struct host;
typedef void (*host_message_callback)( struct msg *msg, void *context );

HRESULT host_start( const WCHAR *user_data_folder, const char *host_args, HWND window, struct host **out );
/* a message as if from the host for an object's message window */
void post_loader_message( HWND window, UINT type, UINT view );
void host_release( struct host *host );
void host_detach( struct host *host, HWND window );
void host_add_ref( struct host *host );
HRESULT host_send( struct host *host, struct msg_writer *w );   /* frees the writer's buffer */
UINT host_new_request( struct host *host );
UINT host_new_view( struct host *host );
DWORD host_pid( struct host *host );
/* Messages of a view are posted to this window, as WM_WV2_MESSAGE. */
void host_register_view( struct host *host, UINT view, HWND window );
void host_unregister_view( struct host *host, UINT view );
const WCHAR *host_browser_version( struct host *host );
const WCHAR *host_profile_folder( struct host *host );

/* A message-only window calling callback( context, msg ) for each WM_WV2_MESSAGE. */
HWND message_window_create( void (*callback)( void *, struct msg * ), void *context, LONG *ref );
void *message_window_object( HWND hwnd );
void message_lock( void );
void message_unlock( void );
void messages_hold( void );
void messages_unhold( void );
void message_delivered( void );
void message_returned( void );
IErrorInfo *error_record_take( void );
struct webview;
/* Whether a helper of the application says that a member of a host object is a method */
BOOL webview_is_method( struct webview *webview, IDispatch *object, const WCHAR *member );
void error_record_put_back( IErrorInfo *info );
/* a call into the application that does not come with a message or an event */
#define CALL_APPLICATION( call ) do { IErrorInfo *record__ = error_record_take(); call; \
                                      error_record_put_back( record__ ); } while (0)
BOOL object_try_ref( LONG *ref );
void message_window_detach( HWND hwnd, struct host *host );
void message_window_destroy( HWND hwnd, struct host *host );
BOOL json_valid_w( const WCHAR *text );
void host_kill( struct host *host );
BOOL json_valid( const char *utf8 );
void host_reply_default( struct host *host, const struct msg *msg );
/* posted by the loader to a controller's message window once it is closed */
#define WV2_LOADER_CLOSED 0x7ffe
/* the same, once a method of the application that went on has ended */
#define WV2_LOADER_METHOD_ENDED 0x7ffd

/* A posted message carrying a struct msg for a window of ours. */
#define WM_WV2_MESSAGE (WM_APP + 0x7a2)
#define WM_WV2_FOCUS_CHANGED (WM_APP + 0x7a3)
#define WM_WV2_MOVE_FOCUS (WM_APP + 0x7a4)
#define WM_WV2_CHECK_SCALE (WM_APP + 0x7a5)

/* Events */

struct event_list
{
    struct list handlers;
};

void event_list_init( struct event_list *list );
void event_list_clear( struct event_list *list );
HRESULT event_add( struct event_list *list, IUnknown *handler, EventRegistrationToken *token );
HRESULT event_remove( struct event_list *list, EventRegistrationToken token );
/* Call Invoke( sender, args ) of each handler. */
void event_invoke( struct event_list *list, IUnknown *sender, IUnknown *args );
BOOL event_has_handlers( const struct event_list *list );

/* Objects */

struct environment;
struct controller;
struct webview;

HRESULT environment_create( const WCHAR *user_data_folder, const char *host_args, BOOL awaits_tasks,
                            ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *handler );
struct host *environment_host( ICoreWebView2Environment *iface );
ICoreWebView2Environment *environment_iface( struct environment *env );
BOOL environment_awaits_tasks( ICoreWebView2Environment *iface );

HRESULT controller_create( struct environment *env, HWND parent, ICoreWebView2ControllerOptions *options,
                           ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *handler );
HRESULT controller_create_composition( struct environment *env, HWND parent, ICoreWebView2ControllerOptions *options,
                           ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *handler );
HWND controller_window( struct controller *controller );
UINT controller_dpi( struct controller *controller );
BOOL controller_pixel_dpi( struct controller *controller, UINT *app, UINT *screen );
void controller_get_profile_options( struct controller *controller, const WCHAR **name, const WCHAR **script_locale,
                                     BOOL *in_private );
void controller_got_focus( struct controller *controller );
BOOL controller_accelerator_key( struct controller *controller, const struct msg *msg, BOOL *browser_key );

struct webview *webview_create( struct controller *controller, ICoreWebView2Environment *env, struct host *host,
                                UINT view );
ICoreWebView2 *webview_iface( struct webview *webview );
void webview_handle_message( struct webview *webview, const struct msg *msg );
void webview_close( struct webview *webview );
void webview_save_as_key( struct webview *webview );
BOOL webview_browser_accelerators( struct webview *webview );
HRESULT webview_frame_execute_script( struct webview *webview, UINT32 frame_id, const WCHAR *script,
                                      ICoreWebView2ExecuteScriptCompletedHandler *handler );
HRESULT webview_frame_post_message( struct webview *webview, UINT32 frame_id, const WCHAR *json );
HRESULT webview_frame_post_message_string( struct webview *webview, UINT32 frame_id, const WCHAR *str );
HRESULT webview_frame_post_shared_buffer( struct webview *webview, UINT32 frame_id,
        ICoreWebView2SharedBuffer *buffer, COREWEBVIEW2_SHARED_BUFFER_ACCESS access, LPCWSTR additional_data );
void webview_update_event_flags( struct webview *webview );

HRESULT settings_create( struct webview *webview, ICoreWebView2Settings **out );
void settings_detach( ICoreWebView2Settings *iface );
enum setting_flag { SETTING_SCRIPT, SETTING_HOST_OBJECTS, SETTING_DEFAULT_SCRIPT_DIALOGS,
                    SETTING_STATUS_BAR, SETTING_DEV_TOOLS, SETTING_ZOOM_CONTROL, SETTING_ERROR_PAGE,
                    SETTING_PINCH_ZOOM };
BOOL settings_flag( ICoreWebView2Settings *iface, enum setting_flag flag );
BOOL settings_context_menus( ICoreWebView2Settings *iface );
BOOL settings_accelerator_keys( ICoreWebView2Settings *iface );
void webview_settings_changed( struct webview *webview );
void webview_fail_pending( struct webview *webview );
void webview_end_scripts( struct webview *webview );
void webview_set_visible( struct webview *webview, BOOL visible );
void webview_detach_controller( struct webview *webview );

/* event arguments and helper objects, args.c */
ICoreWebView2NavigationStartingEventArgs *navigation_starting_args_create( const WCHAR *uri, BOOL user, BOOL redirect,
        UINT64 id, COREWEBVIEW2_NAVIGATION_KIND kind );
BOOL navigation_starting_args_cancel( ICoreWebView2NavigationStartingEventArgs *iface );
ICoreWebView2ContentLoadingEventArgs *content_loading_args_create( UINT64 id, BOOL is_error );
ICoreWebView2NavigationCompletedEventArgs *navigation_completed_args_create( BOOL success, int status, int http_status, UINT64 id );
ICoreWebView2DOMContentLoadedEventArgs *dom_content_loaded_args_create( UINT64 id );
ICoreWebView2SourceChangedEventArgs *source_changed_args_create( BOOL new_document );
ICoreWebView2WebMessageReceivedEventArgs *web_message_args_create( const WCHAR *source, const WCHAR *json );
ICoreWebView2NewWindowRequestedEventArgs *new_window_args_create( const WCHAR *uri, BOOL user,
        const WCHAR *name, const WCHAR *frame_name, const WCHAR *frame_source,
        BOOL has_position, UINT32 left, UINT32 top, BOOL has_size, UINT32 width, UINT32 height,
        BOOL menu_bar, BOOL status_bar, BOOL toolbar, BOOL scrollbars,
        void (*done)( void *, BOOL ), void *context );
void new_window_args_complete( ICoreWebView2NewWindowRequestedEventArgs *iface );
ICoreWebView2AcceleratorKeyPressedEventArgs *accelerator_args_create( BOOL down, UINT vk, UINT modifiers, BOOL repeat,
                                                                        BOOL browser_key );
BOOL accelerator_args_handled( ICoreWebView2AcceleratorKeyPressedEventArgs *iface, BOOL *browser_key );

/* additional objects, extra.c */
HRESULT execute_script_result_create( BOOL succeeded, const WCHAR *json, const WCHAR *error,
                                      ICoreWebView2ExecuteScriptResult **out );
HRESULT execute_script_result_create_ex( BOOL succeeded, const WCHAR *json, const WCHAR *error,
                                         const WCHAR *name, UINT32 line, UINT32 column,
                                         const WCHAR *details_json,
                                         ICoreWebView2ExecuteScriptResult **out );
HRESULT frame_info_create( const WCHAR *name, const WCHAR *source, ICoreWebView2FrameInfo **out );
HRESULT frame_info_collection_create_empty( ICoreWebView2FrameInfoCollection **out );
HRESULT webview_navigate_opened( ICoreWebView2 *iface, const WCHAR *uri );
HRESULT frame_info_collection_create( const struct msg *msg, UINT first, ICoreWebView2FrameInfoCollection **out );
HRESULT process_infos_create( DWORD pid, void **out );
HRESULT process_extended_infos_create( DWORD pid, void **out );
HRESULT controller_options_create( ICoreWebView2ControllerOptions **out );
COREWEBVIEW2_COLOR controller_default_background( void );

/* file system handles and object collections, fshandle.c */
HRESULT fs_handle_create( const WCHAR *path, COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND kind,
                          COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION permission,
                          ICoreWebView2FileSystemHandle **out );
HRESULT fs_handles_write( struct msg_writer *w, ICoreWebView2ObjectCollectionView *objects );
HRESULT object_collection_create( UINT32 count, IUnknown **items, ICoreWebView2ObjectCollection **out );

/* Save As and save security checks, saveas.c */
struct save_as;
struct save_as *save_as_create( struct host *host, UINT view, struct controller *controller, IUnknown *sender,
                                struct event_list *showing, struct event_list *security );
void save_as_destroy( struct save_as *save_as );
HRESULT save_as_show( struct save_as *save_as, ICoreWebView2ShowSaveAsUICompletedHandler *handler );
BOOL save_as_handle_message( struct save_as *save_as, const struct msg *msg );
void save_security_check( struct event_list *list, IUnknown *sender, const WCHAR *url, const WCHAR *path,
                          void (*done)( void *context, BOOL cancel ), void *context );

/* web notifications, notification.c */
struct notifications;
struct notifications *notifications_create( struct host *host, UINT view );
void notifications_destroy( struct notifications *list );
void notifications_received( struct notifications *list, struct event_list *event, IUnknown *sender,
                             const struct msg *msg );
void notifications_close_requested( struct notifications *list, const struct msg *msg );

/* screen capture, capture.c */
void screen_capture_starting( struct list *frames, UINT32 frame_id, struct event_list *webview_event,
                              IUnknown *sender, const WCHAR *frame_name, const WCHAR *frame_source,
                              void (*done)( void *context, BOOL cancel ), void *context );
BOOL frames_have_screen_capture_handlers( struct list *frames );
void frame_obj_screen_capture_starting( struct list *frames, UINT32 id, IUnknown *args );
const WCHAR *frame_obj_name( struct list *frames, UINT32 id );
void frame_obj_child_created( struct list *frames, UINT32 parent, IUnknown *args );
BOOL frames_have_worker_handlers( struct list *frames );
void frame_obj_dedicated_worker_created( struct list *frames, UINT32 id, IUnknown *args );
BOOL settings_web_messages( ICoreWebView2Settings *iface );
WCHAR *quote_wstr_json( const WCHAR *str );
void workers_created( struct list *workers, struct host *host, UINT32 view, ICoreWebView2Settings *settings,
                      struct list *frames, struct event_list *webview_event, IUnknown *sender,
                      const struct msg *msg );
BOOL workers_destroyed( struct list *workers, UINT32 id );
BOOL workers_message( struct list *workers, const struct msg *msg );
struct profile_workers;
WCHAR *url_origin( const WCHAR *url );
struct profile_workers *profile_workers_create( struct host *host, UINT32 view, IUnknown *profile );
void profile_workers_set_script_apis( struct profile_workers *pw, BOOL enabled );
HRESULT profile_workers_sw_manager( struct profile_workers *pw, ICoreWebView2ServiceWorkerManager **out );
HRESULT profile_workers_shared_manager( struct profile_workers *pw, ICoreWebView2SharedWorkerManager **out );
BOOL profile_workers_message( struct profile_workers *pw, const struct msg *msg );
void profile_workers_destroy( struct profile_workers *pw );
BOOL profile_worker_message( ICoreWebView2Profile *iface, const struct msg *msg );
void profile_fail_pending( ICoreWebView2Profile *iface, struct host *host );
void profile_workers_fail_pending( struct profile_workers *pw );
void workers_clear( struct list *workers );

/* find in page, find.c */
struct find;
HRESULT find_options_create( ICoreWebView2FindOptions **out );
struct find *find_create( struct host *host, UINT view );
ICoreWebView2Find *find_iface( struct find *find );
void find_handle_result( struct find *find, INT32 count, INT32 ordinal, BOOL final_update );
void find_detach( struct find *find );
HRESULT pointer_info_create( ICoreWebView2PointerInfo **out );
HRESULT print_settings_create( ICoreWebView2PrintSettings **out );
HRESULT process_failed_args_create( COREWEBVIEW2_PROCESS_FAILED_KIND kind,
                                    COREWEBVIEW2_PROCESS_FAILED_REASON reason, int exit_code,
                                    const WCHAR *description, ICoreWebView2FrameInfoCollection *frames,
                                    ICoreWebView2ProcessFailedEventArgs **out );
HRESULT object_collection_view_create( IUnknown **items, UINT count, ICoreWebView2ObjectCollectionView **out );
HRESULT object_collection_view_create_empty( ICoreWebView2ObjectCollectionView **out );
HRESULT region_rects_create( const RECT *rects, UINT count, ICoreWebView2RegionRectCollectionView **out );
HRESULT region_rects_create_empty( ICoreWebView2RegionRectCollectionView **out );
HRESULT window_features_create( ICoreWebView2WindowFeatures **out );
HRESULT window_features_create_ex( BOOL has_position, UINT32 left, UINT32 top,
        BOOL has_size, UINT32 width, UINT32 height,
        BOOL menu_bar, BOOL status_bar, BOOL toolbar, BOOL scrollbars,
        ICoreWebView2WindowFeatures **out );
HRESULT cookie_manager_create( struct host *host, UINT view, ICoreWebView2CookieManager **out );
HRESULT cookie_manager_complete_result( struct host *host, const struct msg *msg );
void profile_clear_complete( struct host *host, const struct msg *msg );
HRESULT profile_create( struct host *host, UINT view, const WCHAR *name, const WCHAR *path, BOOL in_private,
                        ICoreWebView2Profile **out );
HRESULT cdp_event_args_create( const WCHAR *json, const WCHAR *session_id,
                               ICoreWebView2DevToolsProtocolEventReceivedEventArgs **out );
HRESULT context_menu_item_create( const WCHAR *label, IStream *icon, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND kind,
                                  INT32 command_id, ICoreWebView2ContextMenuItem **out );
HRESULT context_menu_args_create( POINT location, const WCHAR *page_uri, const WCHAR *frame_uri,
        BOOL editable, BOOL main_frame, const WCHAR *link_uri, const WCHAR *link_text,
        const WCHAR *source_uri, const WCHAR *selection_text, int media_type,
        const void *menu_items, UINT menu_items_size,
        void (*done)( void *, BOOL, INT32, ICoreWebView2ContextMenuRequestedEventArgs * ), void *context,
        ICoreWebView2ContextMenuRequestedEventArgs **out );
void context_menu_args_complete( ICoreWebView2ContextMenuRequestedEventArgs *iface );
BYTE *context_menu_args_serialize_items( ICoreWebView2ContextMenuRequestedEventArgs *iface, UINT *size );
HRESULT context_menu_args_snapshot_items( ICoreWebView2ContextMenuRequestedEventArgs *iface,
        ICoreWebView2ContextMenuItem ***items, UINT *count );
void context_menu_item_invoke_selected( ICoreWebView2ContextMenuItem *iface );
HRESULT basic_auth_args_create( const WCHAR *uri, const WCHAR *challenge,
        void (*done)( void *, BOOL, const WCHAR *, const WCHAR * ), void *context,
        ICoreWebView2BasicAuthenticationRequestedEventArgs **out );
void basic_auth_args_complete( ICoreWebView2BasicAuthenticationRequestedEventArgs *iface );
HRESULT external_uri_args_create( const WCHAR *uri, const WCHAR *origin, BOOL user_initiated,
        void (*done)( void *, BOOL ), void *context,
        ICoreWebView2LaunchingExternalUriSchemeEventArgs **out );
void external_uri_args_complete( ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface );
HRESULT non_client_region_args_create( COREWEBVIEW2_NON_CLIENT_REGION_KIND kind,
        ICoreWebView2NonClientRegionChangedEventArgs **out );
HRESULT frame_obj_create( struct webview *webview, struct host *host, UINT view, struct list *frames, UINT32 id,
                          const WCHAR *name, ICoreWebView2Frame **out );
void frame_obj_web_message( struct list *frames, UINT32 id, IUnknown *args );
BOOL frame_obj_navigation_starting( struct list *frames, UINT32 id, const WCHAR *uri, BOOL user, BOOL redirect,
                                    UINT64 navigation_id, struct event_list *webview_event, IUnknown *sender );
void frame_obj_content_loading( struct list *frames, UINT32 id, UINT64 navigation_id );
void frame_obj_dom_content_loaded( struct list *frames, UINT32 id, UINT64 navigation_id );
void frame_obj_navigation_completed( struct list *frames, UINT32 id, BOOL success, int status, UINT64 navigation_id,
                                     struct event_list *webview_event, IUnknown *sender );
BOOL frames_have_permission_handlers( struct list *frames );
BOOL frame_obj_has_permission_handlers( struct list *frames, UINT32 id );
void frame_obj_permission_requested( struct list *frames, UINT32 id, IUnknown *args );
void frames_clear( struct list *frames );
IDispatch *frame_obj_host_object( struct list *frames, UINT32 id, const WCHAR *name, const WCHAR *origin );
WCHAR *origin_normalize( const WCHAR *origin );
void frame_obj_destroy( struct list *frames, UINT32 id );
void frame_obj_update_name( struct list *frames, UINT32 id, const WCHAR *name );
HRESULT frame_created_args_create( ICoreWebView2Frame *frame, ICoreWebView2FrameCreatedEventArgs **out );
HRESULT server_cert_args_create( const WCHAR *uri, COREWEBVIEW2_WEB_ERROR_STATUS error_status,
        const struct msg *msg, void (*done)( void *, COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION ),
        void *context, ICoreWebView2ServerCertificateErrorDetectedEventArgs **out );
void server_cert_args_complete( ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface );
HRESULT client_cert_args_create( const struct msg *msg,
        void (*done)( void *, BOOL, BOOL, ICoreWebView2ClientCertificate * ), void *context,
        ICoreWebView2ClientCertificateRequestedEventArgs **out );
void client_cert_args_complete( ICoreWebView2ClientCertificateRequestedEventArgs *iface );
INT32 client_certificate_get_index( ICoreWebView2ClientCertificate *iface );
HRESULT web_resource_response_view_create( LPCWSTR headers_text, int status, const WCHAR *reason,
        struct webview *webview, const char *content, ICoreWebView2WebResourceResponseView **out );
HRESULT webview_response_content( struct webview *webview, const char *content, IUnknown *handler );
void webview_response_content_hold( struct webview *webview );    /* until dropped */
void webview_response_content_drop( struct webview *webview, const char *content );
HRESULT web_resource_response_received_args_create( ICoreWebView2WebResourceRequest *request,
        ICoreWebView2WebResourceResponseView *response,
        ICoreWebView2WebResourceResponseReceivedEventArgs **out );
HRESULT file_obj_create( const WCHAR *path, ICoreWebView2File **out );
HRESULT browser_extension_create( struct host *host, UINT view, const WCHAR *id, const WCHAR *name, BOOL enabled,
        const WCHAR *path, const WCHAR *marker_path, ICoreWebView2BrowserExtension **out );
BOOL browser_extension_is_removed( ICoreWebView2BrowserExtension *iface );
HRESULT automation_provider_create( HWND hwnd, IUnknown **out );
HRESULT stream_from_bytes( const void *data, UINT len, IStream **out );
HRESULT move_focus_args_create( COREWEBVIEW2_MOVE_FOCUS_REASON reason,
                                ICoreWebView2MoveFocusRequestedEventArgs **out );
BOOL move_focus_args_handled( ICoreWebView2MoveFocusRequestedEventArgs *iface );
HRESULT browser_process_exited_args_create( COREWEBVIEW2_BROWSER_PROCESS_EXIT_KIND kind, UINT32 pid,
                                            ICoreWebView2BrowserProcessExitedEventArgs **out );
HRESULT script_dialog_args_create( const WCHAR *uri, COREWEBVIEW2_SCRIPT_DIALOG_KIND kind, const WCHAR *message,
        const WCHAR *default_text, void (*done)( void *, BOOL, const WCHAR * ), void *context,
        ICoreWebView2ScriptDialogOpeningEventArgs **out );
void script_dialog_args_complete( ICoreWebView2ScriptDialogOpeningEventArgs *iface );
HRESULT permission_args_create( const WCHAR *uri, COREWEBVIEW2_PERMISSION_KIND kind, BOOL user_initiated,
        void (*done)( void *, COREWEBVIEW2_PERMISSION_STATE, BOOL, BOOL ), void *context,
        ICoreWebView2PermissionRequestedEventArgs **out );
void permission_args_complete( ICoreWebView2PermissionRequestedEventArgs *iface );
BOOL download_path_taken( struct list *downloads, INT64 id, const WCHAR *path );
HRESULT download_starting_args_create( struct host *host, UINT view, struct list *downloads, INT64 id,
        const WCHAR *uri, const WCHAR *suggested_name, const WCHAR *full_path, INT64 total_bytes,
        const WCHAR *mime_type, const WCHAR *content_disposition,
        void (*done)( void *, BOOL, BOOL, const WCHAR * ), void *context,
        ICoreWebView2DownloadStartingEventArgs **out );
void download_starting_args_complete( ICoreWebView2DownloadStartingEventArgs *iface );
void download_operations_clear( struct list *downloads );
void download_operation_update( struct list *downloads, INT64 id, COREWEBVIEW2_DOWNLOAD_STATE state,
        INT64 received, INT64 total, COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON interrupt,
        const WCHAR *path, BOOL can_resume );
HRESULT shared_buffer_create( UINT64 size, ICoreWebView2SharedBuffer **out );
const BYTE *shared_buffer_data( ICoreWebView2SharedBuffer *iface, UINT64 *size );
HRESULT shared_buffer_post_to_script( struct host *host, UINT view, UINT32 frame_id,
        ICoreWebView2SharedBuffer *buffer, COREWEBVIEW2_SHARED_BUFFER_ACCESS access, LPCWSTR additional_data );

/* web resources, resource.c */
HRESULT web_request_headers_create_empty( ICoreWebView2HttpRequestHeaders **out );
HRESULT web_response_headers_create( LPCWSTR text, ICoreWebView2HttpResponseHeaders **out );
HRESULT web_resource_request_create( LPCWSTR uri, LPCWSTR method, IStream *content, LPCWSTR headers,
                                     ICoreWebView2WebResourceRequest **out );
HRESULT web_resource_request_get_details( ICoreWebView2WebResourceRequest *iface, WCHAR **uri,
                                          WCHAR **method, WCHAR **headers_text, IStream **content );
HRESULT web_resource_response_create( IStream *content, int status, const WCHAR *reason, const WCHAR *headers,
                                      ICoreWebView2WebResourceResponse **out );
ICoreWebView2WebResourceRequestedEventArgs *web_resource_args_create( const WCHAR *uri, const WCHAR *method,
        const WCHAR *headers, IStream *content, int resource_context,
        void (*done)( void *, ICoreWebView2WebResourceResponse *, ICoreWebView2WebResourceRequest * ),
        void *context );
/* the body, if the application has set one: add it to a message, with 1 or 0 before it */
void web_resource_request_write_content( ICoreWebView2WebResourceRequest *iface, struct msg_writer *w );
void web_resource_args_complete( ICoreWebView2WebResourceRequestedEventArgs *iface );
/* status, reason, headers and body of a response, for the host */
void web_resource_response_write( ICoreWebView2WebResourceResponse *response, struct msg_writer *w );

/* host objects, hostobj.c */
HRESULT host_object_call( IDispatch *object, const char *member, const char *args_json, struct webview *webview,
                          UINT32 frame_id, UINT req, UINT *functions, char **result_json, char **error );
HWND controller_message_window( struct controller *controller );
/* What a page gets for a value, as JSON; and for an error */
char *host_object_value( VARIANT *value, struct webview *webview );
char *host_object_error( HRESULT hr, BSTR description );
/* Whether a method that was called goes on, and the answer to the page's request comes once it ends */
BOOL webview_await_method( struct webview *webview, IDispatch *object, const WCHAR *member, UINT count,
                           VARIANT *result, UINT req );
void release_page_functions( struct webview *webview, UINT32 frame_id, const char *args_json, UINT skip );
/* the host connection and view of a WebView, with a reference on the host */
void webview_connection( struct webview *webview, struct host **host, UINT *view );
HRESULT webview_register_host_object( struct webview *webview, IDispatch *object, WCHAR **name );
IDispatch *webview_find_host_object( struct webview *webview, const WCHAR *name );

/* Helpers */

static inline WCHAR *wcsdup_co( const WCHAR *str )
{
    size_t size = (wcslen( str ) + 1) * sizeof(WCHAR);
    WCHAR *ret = CoTaskMemAlloc( size );
    if (ret) memcpy( ret, str, size );
    return ret;
}

static inline WCHAR *utf8_to_wstr( const char *str, int len )
{
    int count = MultiByteToWideChar( CP_UTF8, 0, str, len, NULL, 0 );
    WCHAR *ret = malloc( (count + 1) * sizeof(WCHAR) );
    if (!ret) return NULL;
    MultiByteToWideChar( CP_UTF8, 0, str, len, ret, count );
    ret[count] = 0;
    return ret;
}

static inline char *wstr_to_utf8( const WCHAR *str )
{
    int count = WideCharToMultiByte( CP_UTF8, 0, str, -1, NULL, 0, NULL, NULL );
    char *ret = malloc( count );
    if (ret) WideCharToMultiByte( CP_UTF8, 0, str, -1, ret, count, NULL, NULL );
    return ret;
}

extern UINT page_dpi(void);

#endif /* __WINE_WEBVIEW2LOADER_PRIVATE_H */
