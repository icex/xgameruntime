/* SPDX-License-Identifier: LGPL-2.1-or-later
 * IMapView<String,StoreLicense> and its iterator. Parameterized IIDs
 * derived from the Windows.Foundation.Collections metadata signatures. */
static const GUID iid_addon = {0x26dc9579,0x4c4f,0x4f30,{0xbc,0x89,0x64,0x9f,0x60,0xe3,0x60,0x55}};
static const GUID iid_map = {0x7d0d74f5,0x4020,0x54aa,{0x9f,0x3d,0x0f,0x17,0x12,0x7a,0xcd,0xdf}};
static const GUID iid_pair = {0x33eefc64,0xef0c,0x5c8d,{0xb6,0x20,0x47,0x6e,0xdf,0x7d,0xf7,0x99}};
static const GUID iid_iterable = {0xca8ba445,0x6f4d,0x5da9,{0x95,0xee,0x42,0xcf,0x11,0x8d,0xef,0x63}};
static const GUID iid_iterator = {0xa1509348,0x6522,0x5062,{0xae,0x86,0xcf,0x59,0x54,0x75,0x92,0x6d}};

struct addon_entry { HSTRING key, offer; };
struct addon_map
{
    LONG ref;
    UINT32 count;
    struct addon_entry *entries;
};

struct projection
{
    const void *vtbl;
    const GUID *iid;
    struct addon_map *map;
    LONG ref;
    UINT32 index;
    struct projection *identity;
};

static const void *const iterable_table[], *const iterator_table[], *const pair_table[], *const addon_table[];

static ULONG WINAPI projection_addref( struct projection *p )
{
    return InterlockedIncrement( &p->identity->ref );
}

static ULONG WINAPI projection_release( struct projection *p )
{
    struct addon_map *map = p->map;
    ULONG ref = InterlockedDecrement( &p->identity->ref );
    UINT32 i;
    if (ref) return ref;
    free( p->identity );
    if (!InterlockedDecrement( &map->ref ))
    {
        for (i = 0; i < map->count; i++)
        {
            WindowsDeleteString( map->entries[i].key );
            WindowsDeleteString( map->entries[i].offer );
        }
        free( map->entries );
        free( map );
    }
    return 0;
}

static HRESULT projection_create( struct addon_map *map, const void *table, const GUID *iid,
                                  UINT32 index, struct projection **out )
{
    struct projection *p;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(p = calloc( iid == &iid_map ? 2 : 1, sizeof(*p) ))) return E_OUTOFMEMORY;
    *p = (struct projection){ table, iid, map, 1, index, p };
    if (iid == &iid_map) p[1] = (struct projection){ iterable_table, &iid_iterable, map, 0, index, p };
    InterlockedIncrement( &map->ref );
    *out = p;
    return S_OK;
}

static HRESULT WINAPI projection_query( struct projection *p, REFIID iid, void **out )
{
    p = p->identity;
    if (!out) return E_POINTER;
    *out = NULL;
    if (is_common_iid(iid) || IsEqualGUID(iid,p->iid)) *out = p;
    else if (p->iid == &iid_map && IsEqualGUID(iid,&iid_iterable)) *out = p + 1;
    else return E_NOINTERFACE;
    projection_addref( p );
    return S_OK;
}

static HRESULT WINAPI projection_name( struct projection *p, HSTRING *out )
{
    static const WCHAR name[] = L"Windows.Services.Store.StoreLicense";
    if (!out) return E_POINTER;
    *out = NULL;
    if (p->iid != &iid_addon) return E_NOTIMPL;
    return WindowsCreateString( name, ARRAY_SIZE(name) - 1, out );
}

#define PROJECTION_BASE projection_query, projection_addref, projection_release, \
    common_GetIids, projection_name, common_GetTrustLevel

static HRESULT WINAPI entry_key( struct projection *p, HSTRING *out )
{
    if (!out) return E_POINTER;
    return WindowsDuplicateString( p->map->entries[p->index].key, out );
}

static HRESULT WINAPI entry_offer( struct projection *p, HSTRING *out )
{
    if (!out) return E_POINTER;
    return WindowsDuplicateString( p->map->entries[p->index].offer, out );
}

static HRESULT WINAPI entry_active( struct projection *p, boolean *out )
{
    if (!out) return E_POINTER;
    /* Only durables confirmed by store_entitlement enter this snapshot. */
    *out = TRUE;
    return S_OK;
}

static HRESULT WINAPI pair_value( struct projection *p, struct projection **out )
{
    return projection_create( p->map, addon_table, &iid_addon, p->index, out );
}

static HRESULT WINAPI iterator_current( struct projection *p, struct projection **out )
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (p->index >= p->map->count) return E_BOUNDS;
    return projection_create( p->map, pair_table, &iid_pair, p->index, out );
}

static HRESULT WINAPI iterator_has( struct projection *p, boolean *out )
{
    if (!out) return E_POINTER;
    *out = p->index < p->map->count;
    return S_OK;
}

static HRESULT WINAPI iterator_next( struct projection *p, boolean *out )
{
    if (!out) return E_POINTER;
    if (p->index < p->map->count) ++p->index;
    return iterator_has( p, out );
}

static HRESULT WINAPI iterator_many( struct projection *p, UINT32 capacity, struct projection **items, UINT32 *count )
{
    HRESULT hr;
    if (!count || (capacity && !items)) return E_POINTER;
    *count = 0;
    while (*count < capacity && p->index < p->map->count)
    {
        if (FAILED(hr = iterator_current( p, items + *count )))
        {
            p->index -= *count;
            while (*count) projection_release( items[--*count] );
            return hr;
        }
        ++*count;
        ++p->index;
    }
    return S_OK;
}

static HRESULT WINAPI map_first( struct projection *p, struct projection **out )
{
    return projection_create( p->map, iterator_table, &iid_iterator, 0, out );
}

static UINT32 map_find( struct addon_map *map, HSTRING key )
{
    UINT32 i;
    INT32 cmp;
    for (i = 0; i < map->count; i++)
        if (SUCCEEDED(WindowsCompareStringOrdinal( key, map->entries[i].key, &cmp )) && !cmp) break;
    return i;
}

static HRESULT WINAPI map_lookup( struct projection *p, HSTRING key, struct projection **out )
{
    UINT32 i = map_find( p->map, key );
    if (!out) return E_POINTER;
    *out = NULL;
    if (i == p->map->count) return E_BOUNDS;
    return projection_create( p->map, addon_table, &iid_addon, i, out );
}

static HRESULT WINAPI map_size( struct projection *p, UINT32 *out )
{
    if (!out) return E_POINTER;
    *out = p->map->count;
    return S_OK;
}

static HRESULT WINAPI map_has( struct projection *p, HSTRING key, boolean *out )
{
    if (!out) return E_POINTER;
    *out = map_find( p->map, key ) < p->map->count;
    return S_OK;
}

static HRESULT WINAPI map_split( struct projection *p, void **left, void **right )
{
    if (!left || !right) return E_POINTER;
    *left = *right = NULL;
    return S_OK;
}

static const void *const addon_table[] = { PROJECTION_BASE, entry_key, entry_active,
    license_get_ExpirationDate, license_get_ExtendedJsonData, entry_offer };
static const void *const pair_table[] = { PROJECTION_BASE, entry_key, pair_value };
static const void *const iterator_table[] = { PROJECTION_BASE, iterator_current, iterator_has, iterator_next, iterator_many };
static const void *const iterable_table[] = { PROJECTION_BASE, map_first };
static const void *const map_table[] = { PROJECTION_BASE, map_lookup, map_size, map_has, map_split };
#undef PROJECTION_BASE

static HRESULT append_addon( void *context, const XStoreProduct *product )
{
    struct addon_map *map = context;
    struct addon_entry *entries;
    WCHAR wide[256];
    char sku[18]; /* "9NBLGGH4R315/000N" */
    HRESULT hr;
    int len;

    /* Product-level entitlement cannot identify a SKU among several. Such an
     * add-on is left out: the game takes it as not owned, and gets the others. */
    if (product->skusCount != 1 || strlen(product->skus[0].skuId) != 4 ||
        strlen(product->storeId) != 12)
    {
        FIXME( "%s has %u SKUs, not listed.\n", debugstr_a(product->storeId), product->skusCount );
        return S_OK;
    }
    if (!(entries = realloc( map->entries, (map->count + 1) * sizeof(*entries) ))) return E_OUTOFMEMORY;
    map->entries = entries;
    entries += map->count;
    memcpy( sku, product->storeId, 12 );
    sku[12] = '/';
    memcpy( sku + 13, product->skus[0].skuId, 5 );
    if (!MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, sku, -1, wide, ARRAY_SIZE(wide) )) return E_FAIL;
    if (FAILED(hr = WindowsCreateString( wide, 17, &entries->key ))) return hr;
    entries->offer = NULL;
    map->count++;
    if (!product->inAppOfferToken) return S_OK;
    len = MultiByteToWideChar( CP_UTF8, MB_ERR_INVALID_CHARS, product->inAppOfferToken, -1, wide, ARRAY_SIZE(wide) );
    if (!len) return E_FAIL;
    return WindowsCreateString( wide, len - 1, &entries->offer );
}
