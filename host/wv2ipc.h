// Copyright 2026 Jabern
// SPDX-License-Identifier: LGPL-2.1-or-later
//
/*
 * Messages between Wine's WebView2Loader.dll and wv2host, the native browser engine
 * process behind it, over a Unix stream socket.
 *
 * A message is a header, then its fields:
 *   uint32 size   bytes after this field
 *   uint32 type   enum wv2_msg
 *   uint32 view   which WebView, 0 for the environment
 *   uint32 req    matches a reply to its request, 0 if none is expected
 *   fields: uint32 length, then that many bytes, UTF-8 text or raw data
 * Numbers are fields holding decimal text.
 *
 * The loader and wv2host both build from this file. WV2_READY carries
 * WV2_PROTOCOL_VERSION, and the loader refuses a host of another version: raise it when a
 * message changes in a way the other side would misread.
 */
#ifndef WV2IPC_H
#define WV2IPC_H

/* The commands of context menu items an application makes are above this one, and above Chromium's */
#define APP_MENU_COMMAND_FIRST 60000

#define WV2_PROTOCOL_VERSION 10

enum wv2_msg
{
    /* Wine -> host */
    WV2_HELLO = 1,          /* version */
    WV2_CREATE,             /* xid, width, height, background ARGB, context menus, accelerator keys, dialogs, profile name, in private, script locale */
    WV2_CLOSE,
    WV2_NAVIGATE,           /* url; 1: for a window a page opened */
    WV2_NAVIGATE_STRING,    /* html */
    WV2_GO_BACK,
    WV2_GO_FORWARD,
    WV2_RELOAD,
    WV2_STOP,
    WV2_EXECUTE_SCRIPT,     /* req; script, frame id (0 main) -> WV2_SCRIPT_RESULT */
    WV2_ADD_DOCUMENT_SCRIPT,/* req; script -> WV2_REPLY: id */
    WV2_REMOVE_DOCUMENT_SCRIPT, /* id */
    WV2_SET_HOST_OBJECTS,   /* names... */
    WV2_HOST_OBJECT_RESULT, /* req; ok (0/1), JSON result or error message */
    WV2_ADD_RESOURCE_FILTER,    /* uri pattern, resource context, source kinds */
    WV2_REMOVE_RESOURCE_FILTER, /* uri pattern, resource context, source kinds */
    WV2_SET_SETTINGS,       /* context menus, accelerator keys, script, web messages, host objects,
                               DevTools, zoom control, error page, pinch zoom, status bar */
    WV2_SET_BACKGROUND,     /* ARGB */
    WV2_SET_ZOOM,           /* factor */
    WV2_SET_SCALE,          /* factor: how much larger the page is drawn than at the browser's own scale */
    WV2_FOCUS,              /* [1: take the X keyboard focus, should a window around the page have it] */
    WV2_UNFOCUS,            /* X window, 0 for the active one: gets the X keyboard focus if the page has it */
    WV2_OPEN_DEVTOOLS,
    WV2_POST_MESSAGE,       /* JSON, frame id (0 main) */
    WV2_POST_SHARED_BUFFER, /* frame id, access, additional data JSON, bytes */
    WV2_MOUSE_INPUT,        /* event kind, virtual keys, mouse data, x, y */
    WV2_POINTER_INPUT,      /* event kind, pointer kind, flags, frame id, x, y */
    WV2_SET_HIDDEN,         /* hidden (0/1) */
    WV2_SET_MUTED,          /* muted (0/1) */
    WV2_SET_VIRTUAL_HOST,   /* host name, unix folder, access kind -> status */
    WV2_CLEAR_VIRTUAL_HOST, /* host name */
    WV2_NAVIGATE_REQUEST,   /* req; uri, method, headers, body */
    WV2_CDP_CALL,           /* req; method, parameters JSON */
    WV2_CAPTURE_PREVIEW,    /* req; format 0 png 1 jpeg, the application's DPI, the page's */
    WV2_PRINT_TO_PDF,       /* req; path, settings fields, then for Print(): 1, printer name, copies */
    WV2_PRINT_UI,           /* kind */
    WV2_GET_FAVICON,        /* req; format 0 png 1 ico */
    WV2_SET_EVENT_FLAGS,    /* bitmask: 1 script dialogs, 2 permissions, 4 downloads, 8 context menus, ... 2048 new windows, 4096 no default script dialogs, 8192 process failures */
    WV2_DOWNLOAD_ACTION,    /* download id, action 0 cancel 1 pause 2 resume */
    WV2_COOKIE_GET,         /* req; uri */
    WV2_COOKIE_SET,         /* url, name, value, domain, path, secure, httponly, same site, has expires, expires */
    WV2_COOKIE_DELETE,      /* url, cookie name */
    WV2_REPLY,              /* req; fields depend on the request */
    WV2_SET_USER_AGENT,     /* user agent string; empty resets to default */
    WV2_EXTENSION_ADD,      /* extension id, unix folder path, enabled */
    WV2_EXTENSION_ENABLE,   /* extension id, enabled */
    WV2_EXTENSION_REMOVE,   /* extension id */
    WV2_SET_PROFILE_PREFS,  /* password autosave (0/1), general autofill (0/1), color scheme (0 auto, 1 light, 2 dark) */
    WV2_CLEAR_BROWSING_DATA,/* req; COREWEBVIEW2_BROWSING_DATA_KINDS, start ms (-1 none), end ms (-1 none) -> WV2_CLEAR_DATA_DONE */
    WV2_FIND,               /* text, forward (0/1), match case (0/1), find next (0/1) -> WV2_FIND_RESULT */
    WV2_STOP_FIND,          /* clear selection (0/1) */
    WV2_SAVE_AS_INFO,       /* req */
    WV2_SAVE_AS,            /* req; kind (0 as loaded, 1 HTML only, 2 MHTML, 3 complete), Unix path */
    WV2_NOTIFICATION_RESULT, /* page notification id, handled by the application (0/1) */
    WV2_NOTIFICATION_REPORT, /* page notification id, 0 shown, 1 clicked, 2 closed */
    WV2_WORKER_POST,        /* worker id, JSON */
    WV2_SW_WATCH,           /* flags: 1 service workers, 2 shared workers, 4 chrome.webview in service workers */
    WV2_SW_LIST,            /* -> WV2_SW_LIST_RESULT once the registrations are all sent */
    WV2_POST_MESSAGE_OBJECTS, /* JSON, frame id, object count, then per object: kind (-1 null, 0 file, 1 directory), read-write (0/1), Unix path, name */

    /* host -> Wine */
    WV2_READY = 100,        /* version, browser version, profiles folder in the user data folder */
    WV2_CREATED,
    WV2_NAVIGATION_STARTING,/* req; url, user initiated, redirect, kind, navigation id -> WV2_REPLY: cancel */
    WV2_SOURCE_CHANGED,     /* url, new document */
    WV2_CONTENT_LOADING,    /* error page, navigation id */
    WV2_DOM_CONTENT_LOADED, /* navigation id */
    WV2_NAVIGATION_COMPLETED, /* success, HTTP status or net error, navigation id, HTTP status or 0 */
    WV2_HISTORY_CHANGED,    /* can go back, can go forward, there was a navigation */
    WV2_TITLE_CHANGED,      /* title */
    WV2_SCRIPT_RESULT,      /* req; ok, JSON result or error message */
    WV2_HOST_OBJECT_CALL,   /* req; object, member, JSON array of arguments, frame id, frame origin,
                               1 if the page is blocked until the answer
                               -> WV2_HOST_OBJECT_RESULT */
    WV2_RESOURCE_REQUEST,   /* req; url, method, headers, resource context, has a body, body -> WV2_REPLY: 1, status, reason,
                               headers, body or 0[, url, method, headers, the application set a body, body] */
    WV2_NEW_WINDOW,         /* req; url, user initiated -> WV2_REPLY: handled */
    WV2_ACCELERATOR_KEY,    /* req; key down (0/1), Windows virtual key, modifiers, repeat -> WV2_REPLY: handled,
                               whether the browser may use the key */
    WV2_GOT_FOCUS,          /* 0: the user clicked in the page, 1: Chromium says so, for whatever reason */
    WV2_WEB_MESSAGE,        /* source url, JSON, frame id (0 main) */
    WV2_PROCESS_FAILED,     /* the browser is gone (the loader posts it to itself) */
    WV2_STATUS_BAR_TEXT,    /* text */
    WV2_AUDIO_STATE,        /* playing 0/1 */
    WV2_CDP_RESULT,         /* req; ok, JSON result or error */
    WV2_CDP_EVENT,          /* method, parameters JSON, session id */
    WV2_CAPTURE_RESULT,     /* req; ok, image bytes or error text */
    WV2_PRINT_RESULT,       /* req; ok, pdf bytes (stream) or error text */
    WV2_FAVICON_URI,        /* uri */
    WV2_FAVICON_RESULT,     /* req; ok, image bytes or error text */
    WV2_CURSOR_CHANGED,     /* cursor type, cursor handle string */
    WV2_SCRIPT_DIALOG,      /* req; kind, uri, message, default text -> WV2_REPLY: accept, result text */
    WV2_PERMISSION_REQUEST, /* req; kind, uri, user initiated, frame id -> WV2_REPLY: state, handled, saves */
    WV2_TAKE_FOCUS,         /* next (1 forward, 0 previous) */
    WV2_DOWNLOAD_STARTING,  /* req; id, url, suggested name, full path, total, mime, disposition, by a "Save as" menu item -> WV2_REPLY: cancel, handled, path, ask the user, whether the loader made the file */
    WV2_DOWNLOAD_UPDATED,   /* id, state, received, total, interrupt reason, full path, can resume */
    WV2_CONTEXT_MENU_REQUEST, /* req; x, y, page url, frame url, editable, main frame, link url, link text, source url, selection text, menu blob, media type -> WV2_REPLY: handled, selected command id */
    WV2_COOKIES_RESULT,     /* req; ok, cookie blob */
    WV2_BASIC_AUTH_REQUEST, /* req; uri, challenge -> WV2_REPLY: cancel, user name, password */
    WV2_FRAME_CREATED,      /* id, name, url, parent frame id (0: the main frame) */
    WV2_FRAME_DESTROYED,    /* id */
    WV2_FRAME_NAME_CHANGED, /* id, name */
    WV2_SERVER_CERT_ERROR,  /* req; uri, error status -> WV2_REPLY: action */
    WV2_CLIENT_CERT_REQUEST,/* req; host, port, is proxy -> WV2_REPLY: cancel, handled */
    WV2_LAUNCH_EXTERNAL_URI,/* uri, initiating origin (empty: the application), user initiated,
                               origin of the page in the WebView */
    WV2_RESOURCE_RESPONSE,  /* url, method, request headers, status, reason, response headers, content id,
                               request has a body, body: the headers of a response are there */
    WV2_RESPONSE_CONTENT,   /* req; content id -> WV2_RESPONSE_CONTENT_RESULT, once it is complete */
    WV2_RESPONSE_CONTENT_DROP,   /* content id: the application can no longer ask for it */
    WV2_RESPONSE_CONTENT_RESULT, /* req; 0 failed or a redirect, 1 content, 2 none to give (too large, a download); bytes */
    WV2_FRAME_NAVIGATION_STARTING, /* req; frame id, url, user initiated, redirect, navigation id -> WV2_REPLY: cancel */
    WV2_FRAME_CONTENT_LOADING,  /* frame id, navigation id */
    WV2_FRAME_NAVIGATION_COMPLETED, /* frame id, success, HTTP status or net error, navigation id */
    WV2_FRAME_DOM_CONTENT_LOADED, /* frame id, navigation id */
    WV2_CONTEXT_MENU_COMMAND, /* command id picked from a native context menu */
    WV2_CLEAR_DATA_DONE,    /* req; ok */
    WV2_SAVE_AS_INFO_RESULT,   /* req; ok, MIME type, title, URL */
    WV2_SAVE_AS_RESULT,        /* req; ok */
    WV2_NOTIFICATION,          /* page notification: id, origin, title, body, direction (0 auto, 1 ltr, 2 rtl),
                                  language, tag, icon, badge, image, renotify, require interaction,
                                  silent (-1 unset, 0, 1), timestamp (ms), vibration (comma separated), frame id */
    WV2_NOTIFICATION_CLOSE,    /* page notification id: the page closed it */
    WV2_SCREEN_CAPTURE_STARTING, /* req; frame id, frame URL; reply: cancel (0/1) */
    WV2_WORKER_CREATED,     /* worker id, script URL, frame id, parent worker id (0: a frame created it), frame URL */
    WV2_WORKER_DESTROYED,   /* worker id */
    WV2_WORKER_MESSAGE,     /* worker id, JSON */
    WV2_SW_REGISTRATION,    /* registration id, scope URL, deleted */
    WV2_SW_VERSION,         /* registration id, version id, script URL, status, running status, worker id */
    WV2_SW_WORKER,          /* worker id, script URL, registration id, version id */
    WV2_SHARED_WORKER,      /* worker id, script URL */
    WV2_SW_LIST_RESULT,     /* (reply) */
    WV2_FIND_RESULT,        /* match count, active match ordinal (1-based, 0 none), final update (0/1) */
    WV2_SET_FRAME_HOST_OBJECTS, /* frame id, names... */
    WV2_CHILD_PROCESS_FAILED,   /* COREWEBVIEW2_PROCESS_FAILED_KIND, _REASON, exit code, then per iframe that
                                   lost its page: name, url */
    WV2_ZOOM_CHANGED,       /* factor: the user zoomed, a navigation ended that, or a factor out of range was adapted */
    WV2_KEYBOARD_GONE,      /* the window the WebView is in took the X keyboard focus from the page */
    WV2_WINDOW_CLOSE,       /* the page called window.close(); it is the only one in the history */
};

/* modifiers of WV2_ACCELERATOR_KEY */
#define WV2_MOD_SHIFT   1
#define WV2_MOD_CONTROL 2
#define WV2_MOD_ALT     4

#endif /* WV2IPC_H */
