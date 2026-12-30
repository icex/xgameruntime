/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Build with MinGW -lruntimeobject -lole32. Run in the launcher's
 * account_roles_fixture.py prefix with its 9TESTROLE0ID config.
 * Arguments: inactive, active, broken or cancel; or addons, with
 * storecontext_fixture.py as the service. */
#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <stdio.h>
#include <assert.h>

typedef struct object { HRESULT (WINAPI **v)(void *, ...); } object;
#define call(p,n,...) ((p)->v[n](p, ##__VA_ARGS__))
static object *activate(const WCHAR *name, const WCHAR *id)
{
    HSTRING str;
    GUID iid;
    object *p = NULL;
    assert(SUCCEEDED(IIDFromString(id, &iid)));
    assert(SUCCEEDED(WindowsCreateString(name, wcslen(name), &str)));
    assert(SUCCEEDED(RoGetActivationFactory(str, &iid, (void **)&p)));
    WindowsDeleteString(str);
    return p;
}

/* one add-on: another is not owned, and one that is has two SKUs */
static void test_addons(object *license)
{
    static const WCHAR *const missing[] = {L"9CATALOG0000/0010", L"9CATALOG0002/0010", L"9CATALOG0002/0011"};
    object *map = NULL, *addon;
    HSTRING str, key;
    UINT32 size = 99, i;
    BYTE flag = 0;

    assert(!call(license, 11, &map) && map);
    assert(!call(map, 7, &size) && size == 1);
    WindowsCreateString(L"9CATALOG0001/0010", 17, &str);
    assert(!call(map, 8, str, &flag) && flag == 1);
    assert(!call(map, 6, str, &addon));
    WindowsDeleteString(str);
    assert(!call(addon, 6, &key) && !wcscmp(WindowsGetStringRawBuffer(key, NULL), L"9CATALOG0001/0010"));
    WindowsDeleteString(key);
    flag = 0;
    assert(!call(addon, 7, &flag) && flag == 1);
    call(addon, 2);
    for (i = 0; i < 3; i++)
    {
        WindowsCreateString(missing[i], 17, &str);
        flag = 1;
        assert(!call(map, 8, str, &flag) && !flag);
        WindowsDeleteString(str);
    }
    call(map, 2);
}

int main(int argc, char **argv)
{
    HRESULT (WINAPI *reg)(void);
    object *factory, *ctx, *op, *info, *license = NULL;
    GUID iid;
    int status = 0, i;
    BYTE active = 2;
    HRESULT hr;

    assert(argc == 2);
    SetErrorMode(SEM_NOGPFAULTERRORBOX);
    assert(SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED)));
    reg = (void *)GetProcAddress(LoadLibraryW(L"xgameruntime.dll"), "DllRegisterServer");
    assert(reg && SUCCEEDED(reg()));
    factory = activate(L"Windows.Services.Store.StoreContext", L"{9c06ee5f-15c0-4e72-9330-d6191cebd19c}");
    assert(!call(factory, 6, &ctx));
    assert(!call(ctx, 11, &op));
    IIDFromString(L"{00000036-0000-0000-c000-000000000046}", &iid);
    assert(!call(op, 0, &iid, &info));
    if (!strcmp(argv[1], "cancel")) assert(!call(info, 9));
    for (i = 0; i < 500 && !status; i++)
    {
        assert(!call(info, 7, &status));
        if (!status) Sleep(10);
    }
    hr = call(op, 8, &license);
    if (!strcmp(argv[1], "cancel")) assert(status == 2 && hr == E_ABORT && !license);
    else if (!strcmp(argv[1], "broken")) assert(status == 3 && FAILED(hr) && !license);
    else
    {
        void *map = (void *)1;
        assert(status == 1 && !hr && license);
        assert(!call(license, 7, &active) && active == !!strcmp(argv[1], "inactive"));
        if (!active) assert(call(license, 11, &map) == E_ACCESSDENIED && !map);
        if (!strcmp(argv[1], "addons")) test_addons(license);
        call(license, 2);
    }
    call(info, 2);
    call(op, 2);
    call(ctx, 2);
    call(factory, 2);
    Sleep(550);
    RoUninitialize();
    printf("ok: %s\n", argv[1]);
    return 0;
}
