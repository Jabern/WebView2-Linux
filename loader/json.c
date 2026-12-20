/*
 * A strict JSON check
 *
 * Copyright 2026 Jabern
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

/* A strict JSON check, for JSON text that the browser runs as script: what an application
 * posts with PostWebMessageAsJson (WebView2 fails invalid JSON with E_INVALIDARG), and page
 * objects echoed back to a page. */

#include "private.h"

/* as deep as Chromium's own JSON parser goes */
#define JSON_MAX_DEPTH 200

static const WCHAR *json_space( const WCHAR *p )
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static BOOL json_hex( WCHAR c )
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static const WCHAR *json_string( const WCHAR *p )
{
    for (p++; *p != '"'; p++)
    {
        if (!*p || *p < 0x20) return NULL;
        if (*p != '\\') continue;
        p++;
        if (*p == 'u')
        {
            if (!json_hex( p[1] ) || !json_hex( p[2] ) || !json_hex( p[3] ) || !json_hex( p[4] )) return NULL;
            p += 4;
        }
        else if (!*p || !wcschr( L"\"\\/bfnrt", *p )) return NULL;
    }
    return p + 1;
}

static const WCHAR *json_number( const WCHAR *p )
{
    if (*p == '-') p++;
    if (*p == '0') p++;
    else if (*p >= '1' && *p <= '9') while (*p >= '0' && *p <= '9') p++;
    else return NULL;
    if (*p == '.')
    {
        p++;
        if (!(*p >= '0' && *p <= '9')) return NULL;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E')
    {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return NULL;
        while (*p >= '0' && *p <= '9') p++;
    }
    return p;
}

static const WCHAR *json_value( const WCHAR *p, UINT depth )
{
    p = json_space( p );
    switch (*p)
    {
    case '"':
        return json_string( p );
    case '{':
    case '[':
    {
        WCHAR close = *p == '{' ? '}' : ']';
        if (depth >= JSON_MAX_DEPTH) return NULL;
        p = json_space( p + 1 );
        if (*p == close) return p + 1;
        for (;;)
        {
            if (close == '}')
            {
                if (*p != '"' || !(p = json_string( p ))) return NULL;
                p = json_space( p );
                if (*p++ != ':') return NULL;
            }
            if (!(p = json_value( p, depth + 1 ))) return NULL;
            p = json_space( p );
            if (*p == close) return p + 1;
            if (*p++ != ',') return NULL;
            p = json_space( p );
        }
    }
    case 't':
        return wcsncmp( p, L"true", 4 ) ? NULL : p + 4;
    case 'f':
        return wcsncmp( p, L"false", 5 ) ? NULL : p + 5;
    case 'n':
        return wcsncmp( p, L"null", 4 ) ? NULL : p + 4;
    default:
        return json_number( p );
    }
}

BOOL json_valid_w( const WCHAR *text )
{
    const WCHAR *end;
    if (!text || !(end = json_value( text, 0 ))) return FALSE;
    return !*json_space( end );
}

BOOL json_valid( const char *utf8 )
{
    WCHAR *text = utf8 ? utf8_to_wstr( utf8, -1 ) : NULL;
    BOOL ret = json_valid_w( text );
    free( text );
    return ret;
}
