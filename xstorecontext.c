/*
 * Xbox Game runtime Library
 *  Windows.Services.Store.StoreContext for packaged desktop titles
 *
 * The interface layouts and ids are taken from nexus-xgameruntime
 * (src/System/Store/StoreContext.h, LGPL-2.1-or-later).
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

/* The licence of the app is the answer of the same check of the Store account
 * that XStoreQueryGameLicenseAsync uses. When that check fails, the operation
 * fails: it never reports a licence. All else is not implemented. */

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "private.h"
#include "unixlib.h"
#include "activation.h"
#include "winstring.h"
#include "winreg.h"

WINE_DEFAULT_DEBUG_CHANNEL(xstore);

static const WCHAR class_name[] = L"Windows.Services.Store.StoreContext";

static const GUID iid_agile            = {0x94ea2b94,0xe9cc,0x49e0,{0xc0,0xff,0xee,0x64,0xca,0x8f,0x5b,0x90}};
static const GUID iid_unknown          = {0x00000000,0x0000,0x0000,{0xc0,0,0,0,0,0,0,0x46}};
static const GUID iid_inspectable      = {0xaf86e2e0,0xb12d,0x4c6a,{0x9c,0x5a,0xd7,0xaa,0x65,0x10,0x1e,0x90}};
static const GUID iid_factory          = {0x00000035,0x0000,0x0000,{0xc0,0,0,0,0,0,0,0x46}};
static const GUID iid_async_info       = {0x00000036,0x0000,0x0000,{0xc0,0,0,0,0,0,0,0x46}};
static const GUID iid_context_statics  = {0x9c06ee5f,0x15c0,0x4e72,{0x93,0x30,0xd6,0x19,0x1c,0xeb,0xd1,0x9c}};
static const GUID iid_context          = {0xac98b6be,0xf4fd,0x4912,{0xba,0xbd,0x50,0x35,0xe5,0xe8,0xbc,0xab}};
static const GUID iid_app_license      = {0xf389f9de,0x73c0,0x45ce,{0x9b,0xab,0xb2,0xfe,0x3e,0x5e,0xaf,0xd3}};
static const GUID iid_async_license    = {0x3866370b,0xafc6,0x5d01,{0x84,0xc2,0x45,0x74,0x62,0x8d,0xe5,0x39}};

enum { ASYNC_STARTED, ASYNC_COMPLETED, ASYNC_CANCELED, ASYNC_ERROR };

/* Every object here starts with a pointer to its table of functions. */
struct object { const void *vtbl; };

#define COMMON( type ) \
    HRESULT (WINAPI *QueryInterface)( type *, REFIID, void ** ); \
    ULONG (WINAPI *AddRef)( type * ); \
    ULONG (WINAPI *Release)( type * ); \
    HRESULT (WINAPI *GetIids)( type *, ULONG *, IID ** ); \
    HRESULT (WINAPI *GetRuntimeClassName)( type *, HSTRING * ); \
    HRESULT (WINAPI *GetTrustLevel)( type *, TrustLevel * );

static HRESULT WINAPI common_GetIids( struct object *iface, ULONG *count, IID **iids )
{
    if (!count || !iids) return E_POINTER;
    *count = 0;
    *iids = NULL;
    return S_OK;
}

static HRESULT WINAPI common_GetTrustLevel( struct object *iface, TrustLevel *level )
{
    if (!level) return E_POINTER;
    *level = BaseTrust;
    return S_OK;
}

static HRESULT WINAPI context_GetRuntimeClassName( struct object *iface, HSTRING *name )
{
    if (!name) return E_POINTER;
    return WindowsCreateString( class_name, ARRAY_SIZE(class_name) - 1, name );
}

static BOOL is_common_iid( REFIID iid )
{
    return IsEqualGUID( iid, &iid_unknown ) || IsEqualGUID( iid, &iid_inspectable ) || IsEqualGUID( iid, &iid_agile );
}

static ULONG WINAPI static_AddRef( struct object *iface ) { return 2; }
static ULONG WINAPI static_Release( struct object *iface ) { return 1; }

/* StoreAppLicense */

struct app_license
{
    struct object iface;
    LONG ref;
    boolean active;
};

static HRESULT WINAPI license_QueryInterface( struct object *iface, REFIID iid, void **out )
{
    struct app_license *impl = (struct app_license *)iface;

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );
    if (!out) return E_POINTER;
    *out = NULL;
    if (!is_common_iid( iid ) && !IsEqualGUID( iid, &iid_app_license ))
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        return E_NOINTERFACE;
    }
    InterlockedIncrement( &impl->ref );
    *out = iface;
    return S_OK;
}

static ULONG WINAPI license_AddRef( struct object *iface )
{
    return InterlockedIncrement( &((struct app_license *)iface)->ref );
}

static ULONG WINAPI license_Release( struct object *iface )
{
    ULONG ref = InterlockedDecrement( &((struct app_license *)iface)->ref );
    if (!ref) free( iface );
    return ref;
}

static HRESULT WINAPI license_GetRuntimeClassName( struct object *iface, HSTRING *name )
{
    static const WCHAR str[] = L"Windows.Services.Store.StoreAppLicense";
    if (!name) return E_POINTER;
    return WindowsCreateString( str, ARRAY_SIZE(str) - 1, name );
}

static HRESULT WINAPI license_get_SkuStoreId( struct object *iface, HSTRING *value )
{
    return value ? E_NOTIMPL : E_POINTER;
}

static HRESULT WINAPI license_get_IsActive( struct object *iface, boolean *value )
{
    if (!value) return E_POINTER;
    *value = !!((struct app_license *)iface)->active;
    TRACE( "iface %p, active %d.\n", iface, *value );
    return S_OK;
}

static HRESULT WINAPI license_get_IsTrial( struct object *iface, boolean *value )
{
    return value ? E_NOTIMPL : E_POINTER;
}

static HRESULT WINAPI license_get_ExpirationDate( struct object *iface, INT64 *value )
{
    return value ? E_NOTIMPL : E_POINTER;
}

static HRESULT WINAPI license_get_ExtendedJsonData( struct object *iface, HSTRING *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    if (!value) return E_POINTER;
    *value = NULL;
    return E_NOTIMPL;
}

#include "addons.h"

static HRESULT WINAPI license_get_AddOnLicenses( struct object *iface, void **value )
{
    struct addon_map *map;
    struct projection *view;
    HRESULT hr;

    if (!value) return E_POINTER;
    *value = NULL;
    if (!((struct app_license *)iface)->active) return E_ACCESSDENIED;
    if (!(map = calloc( 1, sizeof(*map) ))) return E_OUTOFMEMORY;
    if (FAILED(hr = projection_create( map, map_table, &iid_map, 0, &view )))
    {
        free( map );
        return hr;
    }
    hr = xgr_collect_addons( append_addon, map );
    TRACE( "add-ons hr %#lx, count %u.\n", hr, map->count );
    if (FAILED(hr)) projection_release( view );
    else *value = view;
    return hr;
}

static HRESULT WINAPI license_get_TrialTimeRemaining( struct object *iface, INT64 *value )
{
    return value ? E_NOTIMPL : E_POINTER;
}

static HRESULT WINAPI license_get_IsTrialOwnedByThisUser( struct object *iface, boolean *value )
{
    return value ? E_NOTIMPL : E_POINTER;
}

static HRESULT WINAPI license_get_TrialUniqueId( struct object *iface, HSTRING *value )
{
    return value ? E_NOTIMPL : E_POINTER;
}

static const struct
{
    COMMON( struct object )
    HRESULT (WINAPI *get_SkuStoreId)( struct object *, HSTRING * );
    HRESULT (WINAPI *get_IsActive)( struct object *, boolean * );
    HRESULT (WINAPI *get_IsTrial)( struct object *, boolean * );
    HRESULT (WINAPI *get_ExpirationDate)( struct object *, INT64 * );
    HRESULT (WINAPI *get_ExtendedJsonData)( struct object *, HSTRING * );
    HRESULT (WINAPI *get_AddOnLicenses)( struct object *, void ** );
    HRESULT (WINAPI *get_TrialTimeRemaining)( struct object *, INT64 * );
    HRESULT (WINAPI *get_IsTrialOwnedByThisUser)( struct object *, boolean * );
    HRESULT (WINAPI *get_TrialUniqueId)( struct object *, HSTRING * );
}
license_vtbl =
{
    license_QueryInterface, license_AddRef, license_Release,
    common_GetIids, license_GetRuntimeClassName, common_GetTrustLevel,
    license_get_SkuStoreId, license_get_IsActive, license_get_IsTrial, license_get_ExpirationDate,
    license_get_ExtendedJsonData, license_get_AddOnLicenses, license_get_TrialTimeRemaining,
    license_get_IsTrialOwnedByThisUser, license_get_TrialUniqueId,
};

/* IAsyncOperation<StoreAppLicense> */

struct completed_handler
{
    const struct
    {
        HRESULT (WINAPI *QueryInterface)( struct completed_handler *, REFIID, void ** );
        ULONG (WINAPI *AddRef)( struct completed_handler * );
        ULONG (WINAPI *Release)( struct completed_handler * );
        HRESULT (WINAPI *Invoke)( struct completed_handler *, struct object *, int );
    } *vtbl;
};

struct license_operation
{
    struct object iface;
    struct object info;
    LONG ref;
    SRWLOCK lock;
    int status;
    BOOL handler_set;
    HRESULT error;
    struct completed_handler *handler;
    struct app_license *result;
};

static ULONG operation_addref( struct license_operation *impl )
{
    return InterlockedIncrement( &impl->ref );
}

static ULONG operation_release( struct license_operation *impl )
{
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref)
    {
        if (impl->handler) impl->handler->vtbl->Release( impl->handler );
        if (impl->result) license_Release( &impl->result->iface );
        free( impl );
    }
    return ref;
}

static HRESULT operation_query( struct license_operation *impl, REFIID iid, void **out )
{
    TRACE( "operation %p, iid %s, out %p.\n", impl, debugstr_guid( iid ), out );
    if (!out) return E_POINTER;
    *out = NULL;
    if (is_common_iid( iid ) || IsEqualGUID( iid, &iid_async_license )) *out = &impl->iface;
    else if (IsEqualGUID( iid, &iid_async_info )) *out = &impl->info;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        return E_NOINTERFACE;
    }
    operation_addref( impl );
    return S_OK;
}

/* Set the final state once, and tell the handler. */
static void operation_finish( struct license_operation *impl, int status, HRESULT error, struct app_license *result )
{
    struct completed_handler *handler = NULL;
    BOOL first;

    AcquireSRWLockExclusive( &impl->lock );
    if ((first = impl->status == ASYNC_STARTED))
    {
        impl->status = status;
        impl->error = error;
        impl->result = result;
        if ((handler = impl->handler)) handler->vtbl->AddRef( handler );
    }
    ReleaseSRWLockExclusive( &impl->lock );
    if (!first && result) license_Release( &result->iface );
    if (handler)
    {
        handler->vtbl->Invoke( handler, &impl->iface, status );
        handler->vtbl->Release( handler );
    }
}

/* The v1 service supplies only the active flag. No inferred dates or trial details. */
static HRESULT xgr_store_query_app_license( boolean *active )
{
    struct store_entitlement_params ipc = {0};
    NTSTATUS status;

    if (!xgr_config_element( "StoreId", ipc.store_id, sizeof(ipc.store_id) ) ||
        strlen( ipc.store_id ) != 12) return E_INVALIDARG;
    status = XGR_UNIX_CALL( store_entitlement, &ipc );
    if (status == STATUS_IO_TIMEOUT) return HRESULT_FROM_WIN32( ERROR_TIMEOUT );
    if (status) return E_FAIL;
    *active = !!ipc.active;
    return S_OK;
}

static DWORD WINAPI operation_thread( void *arg )
{
    struct license_operation *impl = arg;
    struct app_license *result;
    HRESULT hr = E_OUTOFMEMORY;

    if ((result = calloc( 1, sizeof(*result) )))
    {
        result->iface.vtbl = &license_vtbl;
        result->ref = 1;
        if (FAILED(hr = xgr_store_query_app_license( &result->active )))
        {
            free( result );
            result = NULL;
        }
    }
    TRACE( "licence hr %#lx, active %d.\n", hr, result ? result->active : -1 );
    operation_finish( impl, SUCCEEDED(hr) ? ASYNC_COMPLETED : ASYNC_ERROR, hr, result );
    operation_release( impl );
    return 0;
}

static HRESULT WINAPI operation_QueryInterface( struct object *iface, REFIID iid, void **out )
{
    return operation_query( (struct license_operation *)iface, iid, out );
}
static ULONG WINAPI operation_AddRef( struct object *iface )
{
    return operation_addref( (struct license_operation *)iface );
}
static ULONG WINAPI operation_Release( struct object *iface )
{
    return operation_release( (struct license_operation *)iface );
}

static HRESULT WINAPI operation_GetRuntimeClassName( struct object *iface, HSTRING *name )
{
    static const WCHAR str[] = L"Windows.Foundation.IAsyncOperation`1<Windows.Services.Store.StoreAppLicense>";
    if (!name) return E_POINTER;
    return WindowsCreateString( str, ARRAY_SIZE(str) - 1, name );
}

static HRESULT WINAPI operation_put_Completed( struct object *iface, struct completed_handler *handler )
{
    struct license_operation *impl = (struct license_operation *)iface;
    int status;

    TRACE( "iface %p, handler %p.\n", iface, handler );
    AcquireSRWLockExclusive( &impl->lock );
    if (impl->handler_set)
    {
        ReleaseSRWLockExclusive( &impl->lock );
        return E_ILLEGAL_DELEGATE_ASSIGNMENT;
    }
    impl->handler_set = TRUE;
    if ((impl->handler = handler)) handler->vtbl->AddRef( handler );
    status = impl->status;
    ReleaseSRWLockExclusive( &impl->lock );
    if (status != ASYNC_STARTED && handler) handler->vtbl->Invoke( handler, iface, status );
    return S_OK;
}

static HRESULT WINAPI operation_get_Completed( struct object *iface, struct completed_handler **handler )
{
    struct license_operation *impl = (struct license_operation *)iface;

    if (!handler) return E_POINTER;
    AcquireSRWLockShared( &impl->lock );
    if ((*handler = impl->handler)) (*handler)->vtbl->AddRef( *handler );
    ReleaseSRWLockShared( &impl->lock );
    return S_OK;
}

static HRESULT WINAPI operation_GetResults( struct object *iface, struct object **result )
{
    struct license_operation *impl = (struct license_operation *)iface;
    HRESULT hr;

    TRACE( "iface %p, result %p.\n", iface, result );
    if (!result) return E_POINTER;
    *result = NULL;
    AcquireSRWLockShared( &impl->lock );
    if (impl->status == ASYNC_STARTED) hr = E_ILLEGAL_METHOD_CALL;
    else if (SUCCEEDED(hr = impl->error))
    {
        *result = &impl->result->iface;
        license_AddRef( *result );
    }
    ReleaseSRWLockShared( &impl->lock );
    return hr;
}

static const struct
{
    COMMON( struct object )
    HRESULT (WINAPI *put_Completed)( struct object *, struct completed_handler * );
    HRESULT (WINAPI *get_Completed)( struct object *, struct completed_handler ** );
    HRESULT (WINAPI *GetResults)( struct object *, struct object ** );
}
operation_vtbl =
{
    operation_QueryInterface, operation_AddRef, operation_Release,
    common_GetIids, operation_GetRuntimeClassName, common_GetTrustLevel,
    operation_put_Completed, operation_get_Completed, operation_GetResults,
};

static struct license_operation *impl_from_info( struct object *iface )
{
    return CONTAINING_RECORD( iface, struct license_operation, info );
}
static HRESULT WINAPI info_QueryInterface( struct object *iface, REFIID iid, void **out )
{
    return operation_query( impl_from_info( iface ), iid, out );
}
static ULONG WINAPI info_AddRef( struct object *iface ) { return operation_addref( impl_from_info( iface ) ); }
static ULONG WINAPI info_Release( struct object *iface ) { return operation_release( impl_from_info( iface ) ); }

static HRESULT WINAPI info_get_Id( struct object *iface, UINT32 *id )
{
    if (!id) return E_POINTER;
    *id = 1;
    return S_OK;
}

static HRESULT WINAPI info_get_Status( struct object *iface, int *status )
{
    struct license_operation *impl = impl_from_info( iface );
    if (!status) return E_POINTER;
    AcquireSRWLockShared( &impl->lock );
    *status = impl->status;
    ReleaseSRWLockShared( &impl->lock );
    return S_OK;
}

static HRESULT WINAPI info_get_ErrorCode( struct object *iface, HRESULT *error )
{
    struct license_operation *impl = impl_from_info( iface );
    if (!error) return E_POINTER;
    AcquireSRWLockShared( &impl->lock );
    *error = impl->error;
    ReleaseSRWLockShared( &impl->lock );
    return S_OK;
}

static HRESULT WINAPI info_Cancel( struct object *iface )
{
    TRACE( "iface %p.\n", iface );
    operation_finish( impl_from_info( iface ), ASYNC_CANCELED, E_ABORT, NULL );
    return S_OK;
}

static HRESULT WINAPI info_Close( struct object *iface )
{
    int status;
    info_get_Status( iface, &status );
    return status == ASYNC_STARTED ? E_ILLEGAL_METHOD_CALL : S_OK;
}

static const struct
{
    COMMON( struct object )
    HRESULT (WINAPI *get_Id)( struct object *, UINT32 * );
    HRESULT (WINAPI *get_Status)( struct object *, int * );
    HRESULT (WINAPI *get_ErrorCode)( struct object *, HRESULT * );
    HRESULT (WINAPI *Cancel)( struct object * );
    HRESULT (WINAPI *Close)( struct object * );
}
info_vtbl =
{
    info_QueryInterface, info_AddRef, info_Release,
    common_GetIids, operation_GetRuntimeClassName, common_GetTrustLevel,
    info_get_Id, info_get_Status, info_get_ErrorCode, info_Cancel, info_Close,
};

/* StoreContext */

static HRESULT WINAPI context_QueryInterface( struct object *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );
    if (!out) return E_POINTER;
    if (is_common_iid( iid ) || IsEqualGUID( iid, &iid_context ))
    {
        *out = iface;
        return S_OK;
    }
    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static HRESULT WINAPI context_get_User( struct object *iface, void **user )
{
    TRACE( "iface %p, user %p.\n", iface, user );
    if (!user) return E_POINTER;
    *user = NULL; /* as on Windows for the default context of a desktop app */
    return S_OK;
}

static HRESULT WINAPI context_GetAppLicenseAsync( struct object *iface, struct object **operation )
{
    struct license_operation *impl;
    HANDLE thread;

    TRACE( "iface %p, operation %p.\n", iface, operation );
    if (!operation) return E_POINTER;
    *operation = NULL;
    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->iface.vtbl = &operation_vtbl;
    impl->info.vtbl = &info_vtbl;
    impl->ref = 2; /* the caller's and the thread's */
    InitializeSRWLock( &impl->lock );
    if (!(thread = CreateThread( NULL, 0, operation_thread, impl, 0, NULL )))
    {
        HRESULT hr = HRESULT_FROM_WIN32( GetLastError() );
        free( impl );
        return hr;
    }
    CloseHandle( thread );
    *operation = &impl->iface;
    return S_OK;
}

#define CONTEXT_STUB( name, args ) \
    static HRESULT WINAPI context_##name args \
    { \
        FIXME( #name " stub!\n" ); \
        return E_NOTIMPL; \
    }

CONTEXT_STUB( add_OfflineLicensesChanged, ( struct object *iface, void *handler, INT64 *token ) )
CONTEXT_STUB( remove_OfflineLicensesChanged, ( struct object *iface, INT64 token ) )
CONTEXT_STUB( GetCustomerPurchaseIdAsync, ( struct object *iface, HSTRING ticket, HSTRING user, void **out ) )
CONTEXT_STUB( GetCustomerCollectionsIdAsync, ( struct object *iface, HSTRING ticket, HSTRING user, void **out ) )
CONTEXT_STUB( GetStoreProductForCurrentAppAsync, ( struct object *iface, void **out ) )
CONTEXT_STUB( GetStoreProductsAsync, ( struct object *iface, void *kinds, void *ids, void **out ) )
CONTEXT_STUB( GetAssociatedStoreProductsAsync, ( struct object *iface, void *kinds, void **out ) )
CONTEXT_STUB( GetAssociatedStoreProductsWithPagingAsync, ( struct object *iface, void *kinds, UINT32 max, void **out ) )
CONTEXT_STUB( GetUserCollectionAsync, ( struct object *iface, void *kinds, void **out ) )
CONTEXT_STUB( GetUserCollectionWithPagingAsync, ( struct object *iface, void *kinds, UINT32 max, void **out ) )
CONTEXT_STUB( ReportConsumableFulfillmentAsync, ( struct object *iface, HSTRING id, UINT32 count, GUID tracking, void **out ) )
CONTEXT_STUB( GetConsumableBalanceRemainingAsync, ( struct object *iface, HSTRING id, void **out ) )
CONTEXT_STUB( AcquireStoreLicenseForOptionalPackageAsync, ( struct object *iface, void *package, void **out ) )
CONTEXT_STUB( RequestPurchaseAsync, ( struct object *iface, HSTRING id, void **out ) )
CONTEXT_STUB( RequestPurchaseWithPurchasePropertiesAsync, ( struct object *iface, HSTRING id, void *properties, void **out ) )
CONTEXT_STUB( GetAppAndOptionalStorePackageUpdatesAsync, ( struct object *iface, void **out ) )
CONTEXT_STUB( RequestDownloadStorePackageUpdatesAsync, ( struct object *iface, void *updates, void **out ) )
CONTEXT_STUB( RequestDownloadAndInstallStorePackageUpdatesAsync, ( struct object *iface, void *updates, void **out ) )
CONTEXT_STUB( RequestDownloadAndInstallStorePackagesAsync, ( struct object *iface, void *ids, void **out ) )

/* The functions in the order of the Windows metadata. */
static const void * const context_vtbl[] =
{
    context_QueryInterface, static_AddRef, static_Release,
    common_GetIids, context_GetRuntimeClassName, common_GetTrustLevel,
    context_get_User,
    context_add_OfflineLicensesChanged,
    context_remove_OfflineLicensesChanged,
    context_GetCustomerPurchaseIdAsync,
    context_GetCustomerCollectionsIdAsync,
    context_GetAppLicenseAsync,
    context_GetStoreProductForCurrentAppAsync,
    context_GetStoreProductsAsync,
    context_GetAssociatedStoreProductsAsync,
    context_GetAssociatedStoreProductsWithPagingAsync,
    context_GetUserCollectionAsync,
    context_GetUserCollectionWithPagingAsync,
    context_ReportConsumableFulfillmentAsync,
    context_GetConsumableBalanceRemainingAsync,
    context_AcquireStoreLicenseForOptionalPackageAsync,
    context_RequestPurchaseAsync,
    context_RequestPurchaseWithPurchasePropertiesAsync,
    context_GetAppAndOptionalStorePackageUpdatesAsync,
    context_RequestDownloadStorePackageUpdatesAsync,
    context_RequestDownloadAndInstallStorePackageUpdatesAsync,
    context_RequestDownloadAndInstallStorePackagesAsync,
};

static struct object default_context = { context_vtbl };

/* The factory: IActivationFactory and IStoreContextStatics */

static HRESULT WINAPI factory_QueryInterface( struct object *iface, REFIID iid, void **out );

static HRESULT WINAPI factory_ActivateInstance( struct object *iface, void **instance )
{
    if (!instance) return E_POINTER;
    *instance = NULL;
    return E_NOTIMPL; /* the class has no public constructor */
}

static HRESULT WINAPI statics_GetDefault( struct object *iface, struct object **context )
{
    TRACE( "iface %p, context %p.\n", iface, context );
    if (!context) return E_POINTER;
    *context = &default_context;
    return S_OK;
}

static HRESULT WINAPI statics_GetForUser( struct object *iface, void *user, struct object **context )
{
    TRACE( "iface %p, user %p, context %p.\n", iface, user, context );
    if (!context) return E_POINTER;
    *context = &default_context; /* one user is signed in to a game */
    return S_OK;
}

static const void * const factory_vtbl[] =
{
    factory_QueryInterface, static_AddRef, static_Release,
    common_GetIids, context_GetRuntimeClassName, common_GetTrustLevel,
    factory_ActivateInstance,
};

static const void * const statics_vtbl[] =
{
    factory_QueryInterface, static_AddRef, static_Release,
    common_GetIids, context_GetRuntimeClassName, common_GetTrustLevel,
    statics_GetDefault, statics_GetForUser,
};

static struct object factory = { factory_vtbl };
static struct object statics = { statics_vtbl };

static HRESULT WINAPI factory_QueryInterface( struct object *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );
    if (!out) return E_POINTER;
    *out = NULL;
    if (is_common_iid( iid ) || IsEqualGUID( iid, &iid_factory )) *out = &factory;
    else if (IsEqualGUID( iid, &iid_context_statics )) *out = &statics;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        return E_NOINTERFACE;
    }
    return S_OK;
}

HRESULT WINAPI DllGetActivationFactory( HSTRING classid, void **out )
{
    const WCHAR *name = WindowsGetStringRawBuffer( classid, NULL );

    TRACE( "class %s, out %p.\n", debugstr_w( name ), out );
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (wcscmp( name, class_name )) return CLASS_E_CLASSNOTAVAILABLE;
    *out = &factory;
    return S_OK;
}

/* Written at every start, so that a prefix made by an older runtime gets it. */
HRESULT xgr_store_context_register( void )
{
    static const WCHAR path[] = L"C:\\windows\\system32\\xgameruntime.dll";
    LONG status = RegSetKeyValueW( HKEY_LOCAL_MACHINE,
                                   L"Software\\Microsoft\\WindowsRuntime\\ActivatableClassId\\Windows.Services.Store.StoreContext",
                                   L"DllPath", REG_SZ, path, sizeof(path) );
    return HRESULT_FROM_WIN32( status );
}
