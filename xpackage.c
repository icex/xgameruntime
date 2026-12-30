/*
 * Xbox Game runtime Library
 *  GDK Component: System API -> XPackage
 *
 * Copyright 2026 Olivia Ryan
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

/*
 * The package model, as seen by a single locally-installed title running
 * offline. There is exactly one package -- the game itself -- and it is fully
 * installed, so the questions this API answers have simple, honest answers:
 * the current package identifier is the game's, the mount path is its install
 * directory, enumeration returns that one package, and every chunk is Ready.
 * The download/uninstall entry points that only make sense against a live
 * Store succeed as no-ops rather than failing, because titles call them
 * defensively at startup and an E_NOTIMPL there stops them dead. This is what
 * UE5 GDK titles need in particular: they call XPackageGetMountPath during
 * initialisation and abort if it fails.
 */

#include "private.h"
#include <bcrypt.h>
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(xpackage);

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

/* Older GDKs use the same initial vtable under a different IID. Their
 * package operations occupy the reserved slots in IXPackageImpl. */
static const GUID legacy_package_iid = {0xbe3f3e9f, 0xc4b3, 0x424d,
                                       {0x9a, 0x95, 0xd1, 0xaf, 0x06, 0x05, 0x59, 0xa5}};

/* A mount handle just carries the filesystem path it resolves to. */
struct x_package_mount
{
    char *path;
};

struct x_package_monitor
{
    struct list entry;
    XTaskQueueHandle queue;
    UINT32 interval;
    unsigned int refs, running;
    BOOL closed, complete;
};

struct x_package_progress_registration
{
    struct list entry;
    struct x_package_monitor *monitor;
    XPackageInstallationProgressCallback *callback;
    void *context;
    UINT64 token;
    DWORD thread;
    BOOL removed;
};

static SRWLOCK installation_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE installation_idle = CONDITION_VARIABLE_INIT;
static struct list installation_monitors = LIST_INIT(installation_monitors);
static struct list installation_registrations = LIST_INIT(installation_registrations);
static UINT64 installation_next_token;

struct x_package
{
    IXPackageImpl4 IXPackageImpl4_iface;
    LONG ref;
};

static inline struct x_package *impl_from_IXPackageImpl4( IXPackageImpl4 *iface )
{
    return CONTAINING_RECORD( iface, struct x_package, IXPackageImpl4_iface );
}

/* ---- helpers ------------------------------------------------------------ */

static char *wide_to_utf8( const WCHAR *str )
{
    char *ret;
    int len;

    if (!str) return NULL;
    if (!(len = WideCharToMultiByte( CP_UTF8, 0, str, -1, NULL, 0, NULL, NULL ))) return NULL;
    if (!(ret = malloc( len ))) return NULL;
    WideCharToMultiByte( CP_UTF8, 0, str, -1, ret, len, NULL, NULL );
    return ret;
}

/* Wrap a filesystem path in a mount handle. Shared with XPersistentLocalStorage
 * so both hand back handles XPackageGetMountPath can read. */
void *xgr_make_mount( const char *path )
{
    struct x_package_mount *m;
    SIZE_T len;

    if (!path || !(m = calloc( 1, sizeof(*m) ))) return NULL;
    len = strlen( path ) + 1;
    if (!(m->path = malloc( len )))
    {
        free( m );
        return NULL;
    }
    memcpy( m->path, path, len );
    return m;
}

/* The current package's mount path: its install directory, as a DOS path. */
static char *current_mount_path( void )
{
    WCHAR *root = xgr_package_root();
    char *path;

    if (!root) return NULL;
    path = wide_to_utf8( root );
    free( root );
    return path;
}

/* MicrosoftGame.config text, loaded once (inline or from disk). Under an
 * InitOnce, so threads asking at the same time share one copy rather than
 * each loading their own. */
static BOOL WINAPI init_game_config( INIT_ONCE *once, void *param, void **context )
{
    *context = xgr_load_game_config();
    return TRUE;
}

static const char *game_config( void )
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    void *config = NULL;

    InitOnceExecuteOnce( &once, init_game_config, NULL, &config );
    return config;
}

/* See private.h: the text of <element>text</element> in MicrosoftGame.config. */
BOOL xgr_config_element( const char *element, char *out, SIZE_T cap )
{
    const char *xml = game_config(), *value;
    char tag[64];
    SIZE_T len;

    out[0] = 0;
    if (!xml) return FALSE;
    snprintf( tag, sizeof(tag), "<%s>", element );
    if (!(value = strstr( xml, tag ))) return FALSE;
    value += strlen( tag );
    len = strcspn( value, "<" );
    if (len >= cap) return FALSE;
    memcpy( out, value, len );
    out[len] = 0;
    return TRUE;
}

/* See private.h: the title identity Xbox mints the XSTS title claim from. */
void xgr_title_identity( char *title_id, SIZE_T title_id_len, char *client_id, SIZE_T client_id_len )
{
    char hex[64];

    title_id[0] = client_id[0] = 0;
    /* The config spells TitleId in hexadecimal ("69C7AA31"); every Xbox service
     * and the token endpoints want it decimal, so convert here rather than
     * leaving each caller to guess which form it is holding. */
    if (xgr_config_element( "TitleId", hex, sizeof(hex) ) && hex[0])
        snprintf( title_id, title_id_len, "%lu", strtoul( hex, NULL, 16 ) );
    xgr_config_element( "MSAAppId", client_id, client_id_len );
}

/* See private.h: attr="value" from the first <element ...> in MicrosoftGame.config. */
BOOL xgr_config_attr( const char *element, const char *attr, char *out, SIZE_T cap )
{
    const char *xml = game_config(), *start, *end, *value;
    SIZE_T len;

    out[0] = 0;
    if (!xml || !(start = strstr( xml, element )) || !(end = strchr( start, '>' ))) return FALSE;
    if (!(value = strstr( start, attr )) || value > end) return FALSE;
    value += strlen( attr );
    len = strcspn( value, "\"" );
    if (len >= cap) return FALSE;
    memcpy( out, value, len );
    out[len] = 0;
    return TRUE;
}

/* Fill an XPackageDetails describing the current game package. The strings it
 * points at are owned by the caller-provided storage, valid for the callback. */
static void fill_current_details( XPackageDetails *details, const char *identifier, char *display,
                                  char *description, char *publisher, char *store_id,
                                  char *title_id )
{
    char version[64] = {0};

    memset( details, 0, sizeof(*details) );
    details->packageIdentifier = identifier;
    details->kind = XPackageKind_Game;
    details->displayName = display;
    details->description = description;
    details->publisher = publisher;
    details->storeId = store_id;
    details->titleID = title_id;
    details->installing = FALSE;
    details->ageRestricted = FALSE;
    details->index = 0;
    details->count = 1;

    if (xgr_config_attr( "<Identity", " Version=\"", version, sizeof(version) ))
    {
        unsigned int a = 0, b = 0, c = 0, d = 0;
        sscanf( version, "%u.%u.%u.%u", &a, &b, &c, &d );
        details->version.major = a;
        details->version.minor = b;
        details->version.build = c;
        details->version.revision = d;
    }
}

/* ---- QueryInterface / lifetime ------------------------------------------ */

static HRESULT WINAPI x_package_QueryInterface( IXPackageImpl4 *iface, REFIID iid, void **out )
{
    struct x_package *impl = impl_from_IXPackageImpl4( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown       ) ||
        IsEqualGUID( iid, &legacy_package_iid ) ||
        IsEqualGUID( iid, &IID_IXPackageImpl  ) ||
        IsEqualGUID( iid, &IID_IXPackageImpl2 ) ||
        IsEqualGUID( iid, &IID_IXPackageImpl3 ) ||
        IsEqualGUID( iid, &IID_IXPackageImpl4 ))
    {
        IXPackageImpl_AddRef( *out = &impl->IXPackageImpl4_iface );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI x_package_AddRef( IXPackageImpl4 *iface )
{
    struct x_package *impl = impl_from_IXPackageImpl4( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI x_package_Release( IXPackageImpl4 *iface )
{
    struct x_package *impl = impl_from_IXPackageImpl4( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );
    return ref;
}

/* ---- identity ----------------------------------------------------------- */

static char current_identifier[33];

static BOOL WINAPI init_package_identifier( INIT_ONCE *once, void *param, void **context )
{
    static const char hex[] = "0123456789abcdef";
    UCHAR bytes[16];
    unsigned int i;

    if (BCryptGenRandom( NULL, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG )) return FALSE;
    for (i = 0; i < sizeof(bytes); i++)
    {
        current_identifier[2 * i] = hex[bytes[i] >> 4];
        current_identifier[2 * i + 1] = hex[bytes[i] & 15];
    }
    TRACE( "created an opaque package identifier within the 33-byte GDK limit.\n" );
    return TRUE;
}

/* XPackage identifiers are opaque, per-session installation handles. The
 * package family names used for AppModel and save paths are a different API
 * and can exceed XPACKAGE_IDENTIFIER_MAX_LENGTH (33 including the NUL).
 * Share one identifier between the query and enumeration for this package. */
const char *xgr_current_package_identifier( void )
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

    if (!InitOnceExecuteOnce( &once, init_package_identifier, NULL, NULL )) return NULL;
    return current_identifier;
}

static HRESULT WINAPI x_package_XPackageGetCurrentProcessPackageIdentifier( IXPackageImpl4 *iface, SIZE_T bufferSize, char *buffer )
{
    const char *id;
    SIZE_T len;

    TRACE( "iface %p, bufferSize %Iu, buffer %p.\n", iface, bufferSize, buffer );

    if (!buffer) return E_INVALIDARG;
    if (!(id = xgr_current_package_identifier())) return HRESULT_FROM_WIN32( ERROR_INSTALL_FAILURE );
    len = strlen( id ) + 1;
    if (bufferSize < len)
    {
        return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    }
    memcpy( buffer, id, len );
    return S_OK;
}

static BOOLEAN WINAPI x_package_XPackageIsPackagedProcess( IXPackageImpl4 *iface )
{
    TRACE( "iface %p.\n", iface );
    return TRUE;
}

static HRESULT WINAPI x_package_XPackageGetUserLocale( IXPackageImpl4 *iface, SIZE_T localeSize, char *locale )
{
    WCHAR buf[LOCALE_NAME_MAX_LENGTH];
    char out[LOCALE_NAME_MAX_LENGTH * 3];
    SIZE_T len;

    TRACE( "iface %p, localeSize %Iu, locale %p.\n", iface, localeSize, locale );

    if (!locale) return E_INVALIDARG;
    if (!GetUserDefaultLocaleName( buf, ARRAY_SIZE(buf) )) wcscpy( buf, L"en-US" );
    WideCharToMultiByte( CP_UTF8, 0, buf, -1, out, sizeof(out), NULL, NULL );
    len = strlen( out ) + 1;
    if (localeSize < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( locale, out, len );
    return S_OK;
}

/* ---- installation state ------------------------------------------------- */

static DWORD install_file_attributes( const WCHAR *root, const WCHAR *name )
{
    WCHAR path[MAX_PATH + 48];

    if (swprintf( path, ARRAY_SIZE(path), L"%ls\\%ls", root, name ) < 0)
    {
        SetLastError( ERROR_FILENAME_EXCED_RANGE );
        return INVALID_FILE_ATTRIBUTES;
    }
    return GetFileAttributesW( path );
}

static BOOL install_file_absent( const WCHAR *root, const WCHAR *name )
{
    DWORD error;

    if (install_file_attributes( root, name ) != INVALID_FILE_ATTRIBUTES) return FALSE;
    error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

static BOOL current_installation_complete( const char *identifier )
{
    const char *current = xgr_current_package_identifier();
    WCHAR *root;
    DWORD attributes;
    BOOL result;

    if (!identifier || !current || strcmp( identifier, current ) || !(root = xgr_package_root())) return FALSE;
    /* This metadata is committed only after the streaming installer has
     * finished. An interrupted update can leave the old container in place. */
    attributes = install_file_attributes( root, L".xodus-streaming.msixvc" );
    result = attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY) &&
             install_file_absent( root, L".xodus-streaming-tmp.msixvc" ) &&
             install_file_absent( root, L".ferestre-update-incomplete-v1" );
    free( root );
    return result;
}

/* Callers hold installation_lock for list lookup and reference changes. */
static struct x_package_monitor *find_installation_monitor( XPackageInstallationMonitorHandle handle )
{
    struct x_package_monitor *monitor;

    LIST_FOR_EACH_ENTRY( monitor, &installation_monitors, struct x_package_monitor, entry )
        if (handle == (XPackageInstallationMonitorHandle)monitor) return monitor;
    return NULL;
}

static void release_installation_monitor( struct x_package_monitor *monitor )
{
    AcquireSRWLockExclusive( &installation_lock );
    if (--monitor->refs)
    {
        ReleaseSRWLockExclusive( &installation_lock );
        return;
    }
    list_remove( &monitor->entry );
    ReleaseSRWLockExclusive( &installation_lock );
    if (monitor->queue) IXThreadingImpl_XTaskQueueCloseHandle( x_threading_impl, monitor->queue );
    free( monitor );
}

static struct x_package_progress_registration *find_progress_registration( UINT64 token )
{
    struct x_package_progress_registration *reg;

    LIST_FOR_EACH_ENTRY( reg, &installation_registrations, struct x_package_progress_registration, entry )
        if (reg->token == token) return reg;
    return NULL;
}

static void remove_progress_registration( struct x_package_progress_registration *reg )
{
    list_remove( &reg->entry );
    free( reg );
}

static BOOLEAN unregister_progress( XPackageInstallationMonitorHandle handle, UINT64 token, BOOLEAN wait )
{
    struct x_package_progress_registration *reg;
    BOOLEAN complete = TRUE;

    AcquireSRWLockExclusive( &installation_lock );
    while ((reg = find_progress_registration( token )) && (XPackageInstallationMonitorHandle)reg->monitor == handle)
    {
        reg->removed = TRUE;
        if (!reg->thread)
        {
            remove_progress_registration( reg );
            break;
        }
        /* A callback may unregister itself. It retires the token on return. */
        if (!wait || reg->thread == GetCurrentThreadId())
        {
            complete = FALSE;
            break;
        }
        SleepConditionVariableSRW( &installation_idle, &installation_lock, INFINITE, 0 );
    }
    ReleaseSRWLockExclusive( &installation_lock );
    return complete;
}

static void CALLBACK deliver_installation_progress( void *context, BOOLEAN cancelled )
{
    struct x_package_progress_registration *reg;
    struct x_package_monitor *monitor;

    if (cancelled) return;
    AcquireSRWLockExclusive( &installation_lock );
    reg = find_progress_registration( (UINT_PTR)context );
    if (!reg || reg->removed)
    {
        ReleaseSRWLockExclusive( &installation_lock );
        return;
    }
    monitor = reg->monitor;
    ++monitor->refs;
    ++monitor->running;
    reg->thread = GetCurrentThreadId();
    ReleaseSRWLockExclusive( &installation_lock );

    reg->callback( reg->context, (XPackageInstallationMonitorHandle)monitor );

    AcquireSRWLockExclusive( &installation_lock );
    reg->thread = 0;
    --monitor->running;
    if (reg->removed) remove_progress_registration( reg );
    WakeAllConditionVariable( &installation_idle );
    ReleaseSRWLockExclusive( &installation_lock );
    release_installation_monitor( monitor );
}

static HRESULT WINAPI x_package_XPackageCreateInstallationMonitor( IXPackageImpl4 *iface, const char *packageIdentifier, UINT32 selectorCount, XPackageChunkSelector *selectors, UINT32 minimumUpdateIntervalMs, XTaskQueueHandle queue, XPackageInstallationMonitorHandle *installationMonitor )
{
    struct x_package_monitor *monitor;
    HRESULT hr;

    TRACE( "iface %p, packageIdentifier %s, selectorCount %u, minimumUpdateIntervalMs %u, installationMonitor %p.\n",
           iface, debugstr_a( packageIdentifier ), selectorCount, minimumUpdateIntervalMs, installationMonitor );

    if (!installationMonitor) return E_INVALIDARG;
    *installationMonitor = NULL;
    if (selectorCount && !selectors) return E_INVALIDARG;
    if (!(monitor = calloc( 1, sizeof(*monitor) ))) return E_OUTOFMEMORY;
    if (queue && FAILED(hr = IXThreadingImpl_XTaskQueueDuplicateHandle( x_threading_impl, queue, &monitor->queue )))
    {
        free( monitor );
        return hr;
    }
    /* Ferestre launches complete packages, so every local selection is
     * ready. This does not authorize installs or expose unrelated packages. */
    monitor->complete = current_installation_complete( packageIdentifier );
    monitor->interval = minimumUpdateIntervalMs;
    monitor->refs = 1;
    AcquireSRWLockExclusive( &installation_lock );
    list_add_tail( &installation_monitors, &monitor->entry );
    ReleaseSRWLockExclusive( &installation_lock );
    *installationMonitor = (XPackageInstallationMonitorHandle)monitor;
    return S_OK;
}

static void WINAPI x_package_XPackageCloseInstallationMonitorHandle( IXPackageImpl4 *iface, XPackageInstallationMonitorHandle installationMonitor )
{
    struct x_package_progress_registration *reg, *next;
    struct x_package_monitor *monitor;
    BOOL on_callback = FALSE;

    TRACE( "iface %p, installationMonitor %p.\n", iface, installationMonitor );

    AcquireSRWLockExclusive( &installation_lock );
    if (!(monitor = find_installation_monitor( installationMonitor )) || monitor->closed)
    {
        ReleaseSRWLockExclusive( &installation_lock );
        return;
    }
    monitor->closed = TRUE;
    LIST_FOR_EACH_ENTRY_SAFE( reg, next, &installation_registrations, struct x_package_progress_registration, entry )
    {
        if (reg->monitor != monitor) continue;
        reg->removed = TRUE;
        if (!reg->thread) remove_progress_registration( reg );
        else if (reg->thread == GetCurrentThreadId()) on_callback = TRUE;
    }
    /* Closing from the notification itself is a supported usage. */
    while (!on_callback && monitor->running)
        SleepConditionVariableSRW( &installation_idle, &installation_lock, INFINITE, 0 );
    ReleaseSRWLockExclusive( &installation_lock );
    release_installation_monitor( monitor );
}

static void WINAPI x_package_XPackageGetInstallationProgress( IXPackageImpl4 *iface, XPackageInstallationMonitorHandle installationMonitor, XPackageInstallationProgress *progress )
{
    struct x_package_monitor *monitor;

    TRACE( "iface %p, installationMonitor %p, progress %p.\n", iface, installationMonitor, progress );

    if (!progress) return;
    memset( progress, 0, sizeof(*progress) );
    progress->totalBytes = ~(UINT64)0; /* GDK's sentinel for an unknown total. */
    AcquireSRWLockShared( &installation_lock );
    if ((monitor = find_installation_monitor( installationMonitor )) && monitor->complete)
    {
        /* Retain the existing normalized complete snapshot. Ferestre has
         * only whole-package installs, with no separate launch threshold. */
        progress->totalBytes = progress->installedBytes = progress->launchBytes = 1;
        progress->launchable = progress->completed = TRUE;
    }
    ReleaseSRWLockShared( &installation_lock );
}

static BOOLEAN WINAPI x_package_XPackageUpdateInstallationMonitor( IXPackageImpl4 *iface, XPackageInstallationMonitorHandle installationMonitor )
{
    TRACE( "iface %p, installationMonitor %p.\n", iface, installationMonitor );
    /* A running package has no asynchronous installer to refresh. */
    return FALSE;
}

static HRESULT WINAPI x_package_XPackageRegisterInstallationProgressChanged( IXPackageImpl4 *iface, XPackageInstallationMonitorHandle installationMonitor, void *context, XPackageInstallationProgressCallback *callback, XTaskQueueRegistrationToken *token )
{
    struct x_package_progress_registration *reg;
    struct x_package_monitor *monitor;
    UINT64 id;
    BOOL schedule;
    HRESULT hr;

    TRACE( "iface %p, installationMonitor %p, context %p, callback %p, token %p.\n", iface, installationMonitor, context, callback, token );

    if (!token) return E_INVALIDARG;
    token->token = 0;
    if (!callback) return E_INVALIDARG;
    if (!(reg = calloc( 1, sizeof(*reg) ))) return E_OUTOFMEMORY;
    AcquireSRWLockExclusive( &installation_lock );
    monitor = find_installation_monitor( installationMonitor );
    if (!monitor || monitor->closed || installation_next_token == ~(UINT_PTR)0)
    {
        hr = !monitor || monitor->closed ? E_INVALIDARG : E_OUTOFMEMORY;
        ReleaseSRWLockExclusive( &installation_lock );
        free( reg );
        return hr;
    }
    id = ++installation_next_token;
    reg->token = token->token = id;
    reg->monitor = monitor;
    reg->context = context;
    reg->callback = callback;
    list_add_tail( &installation_registrations, &reg->entry );
    schedule = monitor->complete && monitor->queue && monitor->interval;
    if (schedule) ++monitor->refs;
    ReleaseSRWLockExclusive( &installation_lock );
    if (!schedule) return S_OK;

    /* The queue carries only the unique token. Unregister and close can
     * release the caller's context even if a manual queue never dispatches. */
    hr = IXThreadingImpl_XTaskQueueSubmitDelayedCallback( x_threading_impl, monitor->queue,
        XTaskQueuePort_Completion, monitor->interval, (void *)(UINT_PTR)id, deliver_installation_progress );
    if (FAILED(hr))
    {
        unregister_progress( installationMonitor, id, FALSE );
        token->token = 0;
    }
    release_installation_monitor( monitor );
    return hr;
}

static BOOLEAN WINAPI x_package_XPackageUnregisterInstallationProgressChanged( IXPackageImpl4 *iface, XPackageInstallationMonitorHandle installationMonitor, XTaskQueueRegistrationToken token, BOOLEAN wait )
{
    TRACE( "iface %p, installationMonitor %p, wait %d.\n", iface, installationMonitor, wait );
    return unregister_progress( installationMonitor, token.token, wait );
}

/* ---- chunks (all present) ----------------------------------------------- */

static HRESULT WINAPI x_package_XPackageFindChunkAvailability( IXPackageImpl4 *iface, const char *packageIdentifier, UINT32 selectorCount, XPackageChunkSelector *selectors, XPackageChunkAvailability *availability )
{
    TRACE( "iface %p, packageIdentifier %s, selectorCount %u, availability %p.\n", iface, debugstr_a( packageIdentifier ), selectorCount, availability );

    if (!availability) return E_INVALIDARG;
    *availability = XPackageChunkAvailability_Ready;
    return S_OK;
}

/* The package's layout_*.xml (the chunk map makepkg wrote next to
 * MicrosoftGame.config), NUL-terminated, or NULL when the package has none. */
static char *load_chunk_layout( void )
{
    WCHAR *root, pattern[MAX_PATH], file[MAX_PATH];
    WIN32_FIND_DATAW data;
    HANDLE find, handle;
    DWORD size, read;
    char *xml = NULL;

    if (!(root = xgr_package_root())) return NULL;
    swprintf( pattern, ARRAY_SIZE(pattern), L"%ls\\layout_*.xml", root );
    find = FindFirstFileW( pattern, &data );
    if (find == INVALID_HANDLE_VALUE)
    {
        free( root );
        return NULL;
    }
    FindClose( find );
    swprintf( file, ARRAY_SIZE(file), L"%ls\\%ls", root, data.cFileName );
    free( root );
    handle = CreateFileW( file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
    if (handle == INVALID_HANDLE_VALUE) return NULL;
    size = GetFileSize( handle, NULL );
    if (size && size <= 16 * 1024 * 1024 && (xml = calloc( size + 1, 1 )) &&
        (!ReadFile( handle, xml, size, &read, NULL ) || read != size))
    {
        free( xml );
        xml = NULL;
    }
    CloseHandle( handle );
    return xml;
}

/* Report every chunk of the package, Ready ones included, synchronously on the
 * calling thread, as the GDK does. Titles seed a chunk-id -> availability map
 * and only learn that content is installed from these callbacks: Death
 * Stranding keeps chunks 1-3 at Unavailable when none arrive and then finds no
 * prefetch list for its root asset. Everything here is installed (see
 * XPackageFindChunkAvailability), so each selector is Ready. */
static HRESULT WINAPI x_package_XPackageEnumerateChunkAvailability( IXPackageImpl4 *iface, const char *packageIdentifier, XPackageChunkSelectorType type, void *context, XPackageChunkAvailabilityCallback *callback )
{
    const XPackageChunkAvailability avail = XPackageChunkAvailability_Ready;
    XPackageChunkSelector sel;
    unsigned int count = 0;

    TRACE( "iface %p, packageIdentifier %s, type %d, context %p, callback %p.\n", iface, debugstr_a( packageIdentifier ), type, context, callback );

    if (!packageIdentifier || !callback) return E_INVALIDARG;

    memset( &sel, 0, sizeof(sel) );
    sel.type = type;
    switch (type)
    {
    case XPackageChunkSelectorType_Chunk:
    {
        char *layout = load_chunk_layout();
        const char *pos = layout;
        BOOL more = TRUE;

        while (more && pos && (pos = strstr( pos, "<Chunk " )))
        {
            const char *end = strchr( pos, '>' ), *id = strstr( pos, " Id=\"" );
            char *stop;
            unsigned long value;

            pos += 7;
            if (!end || !id || id > end) continue;
            value = strtoul( id + 5, &stop, 10 );
            /* the non-numeric Registration chunk is not a content chunk */
            if (stop == id + 5 || *stop != '"') continue;
            sel.chunkId = value;
            TRACE( "chunk %u Ready\n", sel.chunkId );
            count++;
            more = callback( context, &sel, avail );
        }
        free( layout );
        if (!count)
        {
            /* no layout with numeric chunks: the package is one launch chunk */
            sel.chunkId = 1;
            TRACE( "no layout; chunk 1 Ready\n" );
            callback( context, &sel, avail );
        }
        break;
    }
    case XPackageChunkSelectorType_Language:
    {
        const char *xml = game_config(), *pos = xml;
        char language[LOCALE_NAME_MAX_LENGTH];
        BOOL more = TRUE;

        while (more && pos && (pos = strstr( pos, "<Resource " )))
        {
            const char *end = strchr( pos, '>' ), *attr = strstr( pos, "Language=\"" );
            SIZE_T len;

            pos += 10;
            if (!end || !attr || attr > end) continue;
            attr += 10;
            len = strcspn( attr, "\"" );
            if (!len || len >= sizeof(language)) continue;
            memcpy( language, attr, len );
            language[len] = 0;
            sel.language = language;
            TRACE( "language %s Ready\n", debugstr_a( language ) );
            more = callback( context, &sel, avail );
        }
        break;
    }
    default:
        /* no tags or optional features are declared */
        break;
    }
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageChangeChunkInstallOrder( IXPackageImpl4 *iface, const char *packageIdentifier, UINT32 selectorCount, XPackageChunkSelector *selectors )
{
    TRACE( "iface %p, packageIdentifier %s, selectorCount %u.\n", iface, debugstr_a( packageIdentifier ), selectorCount );
    /* order is moot when nothing is queued for download */
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageInstallChunks( IXPackageImpl4 *iface, const char *packageIdentifier, UINT32 selectorCount, XPackageChunkSelector *selectors, UINT32 minimumUpdateIntervalMs, BOOLEAN suppressUserConfirmation, XTaskQueueHandle queue, XPackageInstallationMonitorHandle *installationMonitor )
{
    TRACE( "iface %p, packageIdentifier %s, selectorCount %u, installationMonitor %p.\n", iface, debugstr_a( packageIdentifier ), selectorCount, installationMonitor );
    /* nothing to install; hand back a completed monitor */
    return x_package_XPackageCreateInstallationMonitor( iface, packageIdentifier, selectorCount, selectors, minimumUpdateIntervalMs, queue, installationMonitor );
}

static HRESULT WINAPI x_package_XPackageInstallChunksAsync( IXPackageImpl4 *iface, const char *packageIdentifier, UINT32 selectorCount, XPackageChunkSelector *selectors, UINT32 minimumUpdateIntervalMs, BOOLEAN suppressUserConfirmation, XAsyncBlock *asyncBlock )
{
    XPackageInstallationMonitorHandle monitor;
    HRESULT hr;

    TRACE( "iface %p, packageIdentifier %s, selectorCount %u, asyncBlock %p.\n", iface, debugstr_a( packageIdentifier ), selectorCount, asyncBlock );

    if (!asyncBlock) return E_INVALIDARG;
    hr = x_package_XPackageCreateInstallationMonitor( iface, packageIdentifier, selectorCount,
        selectors, minimumUpdateIntervalMs, asyncBlock->queue, &monitor );
    xgr_async_complete( asyncBlock, hr, monitor );
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageInstallChunksResult( IXPackageImpl4 *iface, XAsyncBlock *asyncBlock, XPackageInstallationMonitorHandle *installationMonitor )
{
    void *payload;
    HRESULT hr;

    TRACE( "iface %p, asyncBlock %p, installationMonitor %p.\n", iface, asyncBlock, installationMonitor );

    if (!installationMonitor) return E_INVALIDARG;
    if (!xgr_async_completed( asyncBlock, &hr, &payload )) return E_PENDING;
    *installationMonitor = SUCCEEDED( hr ) ? payload : NULL;
    return hr;
}

static HRESULT WINAPI x_package_XPackageEstimateDownloadSize( IXPackageImpl4 *iface, const char *packageIdentifier, UINT32 selectorCount, XPackageChunkSelector *selectors, UINT64 *downloadSize, BOOLEAN *shouldPresentUserConfirmation )
{
    TRACE( "iface %p, packageIdentifier %s, selectorCount %u, downloadSize %p.\n", iface, debugstr_a( packageIdentifier ), selectorCount, downloadSize );

    if (downloadSize) *downloadSize = 0;
    if (shouldPresentUserConfirmation) *shouldPresentUserConfirmation = FALSE;
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageUninstallChunks( IXPackageImpl4 *iface, const char *packageIdentifier, UINT32 selectorCount, XPackageChunkSelector *selectors )
{
    TRACE( "iface %p, packageIdentifier %s, selectorCount %u.\n", iface, debugstr_a( packageIdentifier ), selectorCount );
    /* refuse to remove the content that is running the game -- but not an error */
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageRegisterPackageInstalledLegacy( IXPackageImpl4 *iface,
    XTaskQueueHandle queue, void *context, XPackageInstalledCallback *callback, XTaskQueueRegistrationToken *token )
{
    TRACE( "iface %p, queue %p, context %p, callback %p, token %p.\n", iface, queue, context, callback, token );
    if (!token) return E_INVALIDARG;
    token->token = 0;
    if (!callback) return E_INVALIDARG;
    return E_NOTIMPL;
}

static BOOLEAN WINAPI x_package_XPackageUnregisterPackageInstalled( IXPackageImpl4 *iface, XTaskQueueRegistrationToken token, BOOLEAN wait )
{
    TRACE( "iface %p, wait %d.\n", iface, wait );
    return TRUE;
}

static HRESULT WINAPI x_package_XPackageMountLegacy( IXPackageImpl4 *iface, const char *identifier,
                                                     XPackageMountHandle *mount )
{
    TRACE( "iface %p, identifier %s, mount %p.\n", iface, debugstr_a( identifier ), mount );
    if (!mount) return E_INVALIDARG;
    *mount = NULL;
    if (!identifier || !*identifier) return E_INVALIDARG;
    /* This API requires the licensed content mount, beyond package discovery. */
    return E_NOTIMPL;
}

/* ---- mount (of the installed content) ----------------------------------- */

static HRESULT WINAPI x_package_XPackageGetMountPathSize( IXPackageImpl4 *iface, XPackageMountHandle mount, SIZE_T *pathSize )
{
    struct x_package_mount *m = (struct x_package_mount *)mount;

    TRACE( "iface %p, mount %p, pathSize %p.\n", iface, mount, pathSize );

    if (!m || !m->path || !pathSize) return E_INVALIDARG;
    *pathSize = strlen( m->path ) + 1;
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageGetMountPath( IXPackageImpl4 *iface, XPackageMountHandle mount, SIZE_T pathSize, char *path )
{
    struct x_package_mount *m = (struct x_package_mount *)mount;
    SIZE_T len;

    TRACE( "iface %p, mount %p, pathSize %Iu, path %p.\n", iface, mount, pathSize, path );

    if (!m || !m->path || !path) return E_INVALIDARG;
    len = strlen( m->path ) + 1;
    if (pathSize < len) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );
    memcpy( path, m->path, len );
    TRACE( "-> %s\n", debugstr_a( m->path ) );
    return S_OK;
}

static void WINAPI x_package_XPackageCloseMountHandle( IXPackageImpl4 *iface, XPackageMountHandle mount )
{
    struct x_package_mount *m = (struct x_package_mount *)mount;

    TRACE( "iface %p, mount %p.\n", iface, mount );
    if (!m) return;
    free( m->path );
    free( m );
}

static HRESULT WINAPI x_package_XPackageGetIdentifierLegacy( IXPackageImpl4 *iface, const char *store,
                                                              SIZE_T size, char *identifier )
{
    const struct xgr_related_package *packages;
    char current_store[64];
    unsigned int count, i;

    TRACE( "iface %p, store %s, size %Iu, identifier %p.\n", iface, debugstr_a( store ), size, identifier );
    if (!identifier || !size) return E_INVALIDARG;
    *identifier = 0;
    if (!store || !*store) return E_INVALIDARG;
    if (size < sizeof(current_identifier)) return HRESULT_FROM_WIN32( ERROR_INSUFFICIENT_BUFFER );

    if (xgr_config_element( "StoreId", current_store, sizeof(current_store) ) && !stricmp( store, current_store ))
        return x_package_XPackageGetCurrentProcessPackageIdentifier( iface, size, identifier );

    count = xgr_related_packages( &packages );
    for (i = 0; i < count; ++i)
    {
        if (stricmp( store, packages[i].store )) continue;
        strcpy( identifier, packages[i].identifier );
        return S_OK;
    }
    return E_INVALIDARG;
}

/* ---- enumeration -------------------------------------------------------- */

/* The launcher supplies only installed content related to this game. Recheck
 * both manifest relationships before exposing any of it. This is installation
 * discovery, not a grant of ownership or a substitute for Store licensing. */
static BOOL xml_attr( const char *xml, const char *element, const char *attr, char *out, SIZE_T cap )
{
    const char *start, *end, *value;
    SIZE_T len;

    out[0] = 0;
    if (!(start = strstr( xml, element )) || !(end = strchr( start, '>' )) ||
        !(value = strstr( start, attr )) || value > end) return FALSE;
    value += strlen( attr );
    len = strcspn( value, "\"" );
    if (len >= cap) return FALSE;
    memcpy( out, value, len );
    out[len] = 0;
    return TRUE;
}

static BOOL xml_element( const char *xml, const char *element, char *out, SIZE_T cap )
{
    char tag[64];
    const char *value;
    SIZE_T len;

    out[0] = 0;
    snprintf( tag, sizeof(tag), "<%s>", element );
    if (!(value = strstr( xml, tag ))) return FALSE;
    value += strlen( tag );
    len = strcspn( value, "<" );
    if (len >= cap) return FALSE;
    memcpy( out, value, len );
    out[len] = 0;
    return TRUE;
}

static struct xgr_related_package related[128];
static unsigned int related_count;

static BOOL read_related( const WCHAR *unix_path, const char *allowed, const char *dependency )
{
    static const char hex[] = "0123456789abcdef";
    struct xgr_related_package *p = related + related_count;
    unsigned int i, a = 0, b = 0, c = 0, d = 0;
    char *xml, *root, version[64];
    WCHAR *file;
    HANDLE handle;
    DWORD size, read;
    UCHAR random[16];

    size = wcslen( unix_path );
    if (*unix_path != '/' || size > 32700 || !(file = calloc( size + 32, sizeof(WCHAR) ))) return FALSE;
    file[0] = 'Z';
    file[1] = ':';
    wcscpy( file + 2, unix_path );
    for (i = 2; file[i]; i++) if (file[i] == '/') file[i] = '\\';
    root = wide_to_utf8( file );
    wcscat( file, L"\\MicrosoftGame.config" );
    handle = CreateFileW( file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
    free( file );
    if (!root || handle == INVALID_HANDLE_VALUE)
    {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle( handle );
        free( root );
        return FALSE;
    }
    size = GetFileSize( handle, NULL );
    if (!size || size > 1024 * 1024 || !(xml = calloc( size + 1, 1 )))
    {
        CloseHandle( handle );
        free( root );
        return FALSE;
    }
    if (!ReadFile( handle, xml, size, &read, NULL ) || read != size)
    {
        CloseHandle( handle );
        free( xml );
        free( root );
        return FALSE;
    }
    CloseHandle( handle );
    if (!strstr( xml, allowed ) || !strstr( xml, dependency )) goto invalid;
    xml_element( xml, "StoreId", p->store, sizeof(p->store) );
    if (strlen( p->store ) != 12 || BCryptGenRandom( NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG ))
        goto invalid;

    xml_attr( xml, "<ShellVisuals", " DefaultDisplayName=\"", p->title, sizeof(p->title) );
    xml_attr( xml, "<ShellVisuals", " Description=\"", p->description, sizeof(p->description) );
    xml_attr( xml, "<ShellVisuals", " PublisherDisplayName=\"", p->publisher, sizeof(p->publisher) );
    xml_attr( xml, "<Identity", " Version=\"", version, sizeof(version) );
    sscanf( version, "%u.%u.%u.%u", &a, &b, &c, &d );
    for (i = 0; i < sizeof(random); i++)
    {
        p->identifier[2 * i] = hex[random[i] >> 4];
        p->identifier[2 * i + 1] = hex[random[i] & 15];
    }
    p->path = root;
    p->details.packageIdentifier = p->identifier;
    p->details.kind = XPackageKind_Content;
    p->details.storeId = p->store;
    p->details.displayName = p->title;
    p->details.description = p->description;
    p->details.publisher = p->publisher;
    p->details.titleID = p->title_id;
    p->details.count = 1;
    p->details.version.major = a;
    p->details.version.minor = b;
    p->details.version.build = c;
    p->details.version.revision = d;
    free( xml );
    return TRUE;

invalid:
    free( xml );
    free( root );
    memset( p, 0, sizeof(*p) );
    return FALSE;
}

static BOOL WINAPI init_related( INIT_ONCE *once, void *param, void **context )
{
    WCHAR *paths, *at, *next;
    char allowed[96], dependency[512], current[64], identity[256];
    DWORD size;

    size = GetEnvironmentVariableW( L"XGR_RELATED_PACKAGE_PATHS", NULL, 0 );
    if (!size || size > 65536) return TRUE;
    if (!(paths = calloc( size, sizeof(WCHAR) ))) return FALSE;
    if (!GetEnvironmentVariableW( L"XGR_RELATED_PACKAGE_PATHS", paths, size ))
    {
        free( paths );
        return TRUE;
    }
    xgr_config_element( "StoreId", current, sizeof(current) );
    xgr_config_attr( "<Identity", " Name=\"", identity, sizeof(identity) );
    snprintf( allowed, sizeof(allowed), "<AllowedProduct>%s</AllowedProduct>", current );
    snprintf( dependency, sizeof(dependency), "<MainPackageDependency Name=\"%s\"", identity );
    for (at = paths; at && *at && related_count < ARRAY_SIZE(related); at = next)
    {
        next = wcschr( at, '\n' );
        if (next) *next++ = 0;
        if (read_related( at, allowed, dependency )) related_count++;
    }
    free( paths );
    return TRUE;
}

unsigned int xgr_related_packages( const struct xgr_related_package **packages )
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

    InitOnceExecuteOnce( &once, init_related, NULL, NULL );
    *packages = related;
    return related_count;
}

const struct xgr_related_package *xgr_related_by_id( const char *id )
{
    const struct xgr_related_package *packages;
    unsigned int i, count = xgr_related_packages( &packages );

    for (i = 0; id && i < count; i++)
        if (!strcmp( id, packages[i].identifier )) return packages + i;
    return NULL;
}

static HRESULT enumerate_current( XPackageKind kind, XPackageEnumerationScope scope, void *context, XPackageEnumerationCallback *callback )
{
    XPackageDetails details;
    const char *identifier;
    char display[256], description[512], publisher[256], store_id[64], title_id[64];

    if (!callback) return E_INVALIDARG;
    if (kind == XPackageKind_Content)
    {
        const struct xgr_related_package *packages;
        unsigned int i, count;

        if (scope == XPackageEnumerationScope_ThisOnly) return S_OK;
        count = xgr_related_packages( &packages );
        for (i = 0; i < count; i++)
        {
            TRACE_(xpackage)( "reporting installed related package %s, store %s\n",
                   debugstr_a( packages[i].identifier ), debugstr_a( packages[i].store ) );
            if (!callback( context, &packages[i].details )) break;
        }
        return S_OK;
    }
    /* Content of other games by the same publisher is not discovered. */
    if (kind == XPackageKind_PublisherContent) return S_OK;
    if (kind != XPackageKind_Game) return E_INVALIDARG;

    if (!(identifier = xgr_current_package_identifier())) return HRESULT_FROM_WIN32( ERROR_INSTALL_FAILURE );

    /* MicrosoftGame.config carries all of this. Reporting the package family
     * name as the display name and blanks for the rest is not harmless: a title
     * looking for itself in the list it just asked for will not recognise the
     * entry, and the ones that key on storeId find nothing at all. */
    if (!xgr_config_attr( "<ShellVisuals", " DefaultDisplayName=\"", display, sizeof(display) ) || !display[0])
        if (!xgr_config_attr( "<Identity", " Name=\"", display, sizeof(display) ))
            strcpy( display, "Game" );
    if (!xgr_config_attr( "<ShellVisuals", " Description=\"", description, sizeof(description) ) || !description[0])
        strcpy( description, display );
    if (!xgr_config_attr( "<ShellVisuals", " PublisherDisplayName=\"", publisher, sizeof(publisher) ))
        publisher[0] = 0;
    if (!xgr_config_element( "StoreId", store_id, sizeof(store_id) )) store_id[0] = 0;
    if (!xgr_config_element( "TitleId", title_id, sizeof(title_id) )) title_id[0] = 0;

    fill_current_details( &details, identifier, display, description, publisher, store_id, title_id );
    TRACE( "reporting package %s (%s), store %s, title %s\n", debugstr_a( identifier ),
           debugstr_a( display ), debugstr_a( store_id ), debugstr_a( title_id ) );
    callback( context, &details );
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageEnumeratePackages( IXPackageImpl4 *iface, XPackageKind kind, XPackageEnumerationScope scope, void *context, XPackageEnumerationCallback *callback )
{
    TRACE( "iface %p, kind %d, scope %d, context %p, callback %p.\n", iface, kind, scope, context, callback );
    return enumerate_current( kind, scope, context, callback );
}

static HRESULT WINAPI x_package_XPackageRegisterPackageInstalled( IXPackageImpl4 *iface, XTaskQueueHandle queue, void *context, XPackageInstalledCallback *callback, XTaskQueueRegistrationToken *token )
{
    TRACE( "iface %p, queue %p, context %p, callback %p, token %p.\n", iface, queue, context, callback, token );
    /* the one package is already installed, so no install event ever fires */
    if (token) token->token = 1;
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageGetWriteStats( IXPackageImpl4 *iface, XPackageWriteStats *writeStats )
{
    TRACE( "iface %p, writeStats %p.\n", iface, writeStats );

    if (!writeStats) return E_INVALIDARG;
    memset( writeStats, 0, sizeof(*writeStats) );
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageUninstallUWPInstance( IXPackageImpl4 *iface, const char *packageName )
{
    TRACE( "iface %p, packageName %s.\n", iface, debugstr_a( packageName ) );
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageEnumerateFeatures( IXPackageImpl4 *iface, const char *packageIdentifier, void *context, XPackageFeatureEnumerationCallback *callback )
{
    TRACE( "iface %p, packageIdentifier %s, context %p, callback %p.\n", iface, debugstr_a( packageIdentifier ), context, callback );
    /* no optional features declared */
    return S_OK;
}

static BOOLEAN WINAPI x_package_XPackageUninstallPackage( IXPackageImpl4 *iface, const char *packageIdentifier )
{
    TRACE( "iface %p, packageIdentifier %s.\n", iface, debugstr_a( packageIdentifier ) );
    return FALSE;
}

/* ---- IXPackageImpl2 / Impl3 (same behaviour) ---------------------------- */

static HRESULT WINAPI x_package_XPackageEnumeratePackages2( IXPackageImpl4 *iface, XPackageKind kind, XPackageEnumerationScope scope, void *context, XPackageEnumerationCallback *callback )
{
    TRACE( "iface %p, kind %d, scope %d, context %p, callback %p.\n", iface, kind, scope, context, callback );
    return enumerate_current( kind, scope, context, callback );
}

static HRESULT WINAPI x_package_XPackageRegisterPackageInstalled2( IXPackageImpl4 *iface, XTaskQueueHandle queue, void *context, XPackageInstalledCallback *callback, XTaskQueueRegistrationToken *token )
{
    TRACE( "iface %p, queue %p, context %p, callback %p, token %p.\n", iface, queue, context, callback, token );
    if (token) token->token = 1;
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageMountWithUiAsync( IXPackageImpl4 *iface, const char *packageIdentifier, XAsyncBlock *async )
{
    struct x_package_mount *mount;

    TRACE( "iface %p, packageIdentifier %s, async %p.\n", iface, debugstr_a( packageIdentifier ), async );

    if (!async) return E_INVALIDARG;
    if (!(mount = calloc( 1, sizeof(*mount) )))
    {
        xgr_async_complete( async, E_OUTOFMEMORY, NULL );
        return S_OK;
    }
    /* Enumerated content mounts its own installation; the current game keeps
     * the existing install-root mount behavior. */
    {
        const struct xgr_related_package *p = xgr_related_by_id( packageIdentifier );
        if (!(mount->path = p ? strdup( p->path ) : current_mount_path()))
        {
            free( mount );
            xgr_async_complete( async, HRESULT_FROM_WIN32( ERROR_INSTALL_FAILURE ), NULL );
            return S_OK;
        }
    }
    xgr_async_complete( async, S_OK, mount );
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageMountWithUiResult( IXPackageImpl4 *iface, XAsyncBlock *async, XPackageMountHandle *mount )
{
    void *payload;
    HRESULT hr;

    TRACE( "iface %p, async %p, mount %p.\n", iface, async, mount );

    if (!mount) return E_INVALIDARG;
    if (!xgr_async_completed( async, &hr, &payload )) return E_PENDING;
    *mount = SUCCEEDED( hr ) ? (XPackageMountHandle)payload : NULL;
    return hr;
}

static HRESULT WINAPI x_package_XPackageEnumeratePackages3( IXPackageImpl4 *iface, XPackageKind kind, XPackageEnumerationScope scope, void *context, XPackageEnumerationCallback *callback )
{
    TRACE( "iface %p, kind %d, scope %d, context %p, callback %p.\n", iface, kind, scope, context, callback );
    return enumerate_current( kind, scope, context, callback );
}

static HRESULT WINAPI x_package_XPackageRegisterPackageInstalled3( IXPackageImpl4 *iface, XTaskQueueHandle queue, void *context, XPackageInstalledCallback *callback, XTaskQueueRegistrationToken *token )
{
    TRACE( "iface %p, queue %p, context %p, callback %p, token %p.\n", iface, queue, context, callback, token );
    if (token) token->token = 1;
    return S_OK;
}

static HRESULT WINAPI x_package_XPackageGetKind( IXPackageImpl4 *iface, const char *packageIdentifier, XPackageKind *kind )
{
    const struct xgr_related_package *package;
    const char *current;

    TRACE( "iface %p, packageIdentifier %s, kind %p.\n", iface, debugstr_a( packageIdentifier ), kind );

    if (!packageIdentifier || !kind) return E_INVALIDARG;
    if ((current = xgr_current_package_identifier()) && !strcmp( packageIdentifier, current ))
    {
        *kind = XPackageKind_Game;
        return S_OK;
    }
    if (!(package = xgr_related_by_id( packageIdentifier ))) return E_INVALIDARG;
    *kind = package->details.kind;
    return S_OK;
}

static const struct IXPackageImpl4Vtbl x_package_vtbl =
{
    x_package_QueryInterface,
    x_package_AddRef,
    x_package_Release,
    /* IXPackageImpl methods */
    x_package_XPackageGetCurrentProcessPackageIdentifier,
    x_package_XPackageIsPackagedProcess,
    x_package_XPackageCreateInstallationMonitor,
    x_package_XPackageCloseInstallationMonitorHandle,
    x_package_XPackageGetInstallationProgress,
    x_package_XPackageUpdateInstallationMonitor,
    x_package_XPackageRegisterInstallationProgressChanged,
    x_package_XPackageUnregisterInstallationProgressChanged,
    x_package_XPackageGetUserLocale,
    x_package_XPackageFindChunkAvailability,
    x_package_XPackageEnumerateChunkAvailability,
    x_package_XPackageChangeChunkInstallOrder,
    x_package_XPackageInstallChunks,
    x_package_XPackageInstallChunksAsync,
    x_package_XPackageInstallChunksResult,
    x_package_XPackageEstimateDownloadSize,
    x_package_XPackageUninstallChunks,
    x_package_XPackageEnumeratePackages,
    x_package_XPackageRegisterPackageInstalledLegacy,
    x_package_XPackageUnregisterPackageInstalled,
    x_package_XPackageMountLegacy,
    x_package_XPackageGetMountPathSize,
    x_package_XPackageGetMountPath,
    x_package_XPackageCloseMountHandle,
    x_package_XPackageGetIdentifierLegacy,
    x_package_XPackageEnumeratePackages,
    x_package_XPackageRegisterPackageInstalled,
    x_package_XPackageGetWriteStats,
    x_package_XPackageEnumerateFeatures,
    x_package_XPackageUninstallUWPInstance,
    x_package_XPackageEnumerateFeatures,
    x_package_XPackageUninstallPackage,
    /* IXPackageImpl2 methods */
    x_package_XPackageEnumeratePackages2,
    x_package_XPackageRegisterPackageInstalled2,
    x_package_XPackageMountWithUiAsync,
    x_package_XPackageMountWithUiResult,
    /* IXPackageImpl3 methods */
    x_package_XPackageEnumeratePackages3,
    x_package_XPackageRegisterPackageInstalled3,
    /* IXPackageImpl4 methods */
    x_package_XPackageGetKind,
};

static struct x_package x_package =
{
    {&x_package_vtbl},
    0,
};

IXPackageImpl *x_package_impl = (IXPackageImpl *)&x_package.IXPackageImpl4_iface;
