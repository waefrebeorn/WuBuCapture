/* Isolate exactly which texture flag combination this driver accepts.
   CreateTexture2D returning 0x80070057 for every variant above tells us
   nothing; this tries them one at a time and names the failing bit. */
#define COBJMACROS 1
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>

int main(void) {
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) { printf("device hr=0x%08lx\n", (unsigned long)hr); return 1; }
    printf("feature level 0x%x\n", (unsigned)fl);

    struct { const char *name; UINT misc; UINT bind; UINT usage; int withInit; } cases[] = {
        { "plain DEFAULT SRV|RTV",                 0, D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 1 },
        { "SHARED_NTHANDLE SRV|RTV",               D3D11_RESOURCE_MISC_SHARED_NTHANDLE, D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 1 },
        { "SHARED_NTHANDLE|KEYEDMUTEX SRV|RTV",    D3D11_RESOURCE_MISC_SHARED_NTHANDLE|D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 1 },
        { "SHARED_NTHANDLE|KEYEDMUTEX no init",    D3D11_RESOURCE_MISC_SHARED_NTHANDLE|D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 0 },
        { "legacy SHARED SRV|RTV",                 D3D11_RESOURCE_MISC_SHARED, D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET, D3D11_USAGE_DEFAULT, 1 },
        { "NTHANDLE SRV|RTV|UAV",                  D3D11_RESOURCE_MISC_SHARED_NTHANDLE, D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET|D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 1 },
    };

    static unsigned char pix[256*256*4];
    for (size_t i = 0; i < sizeof(pix); i++) pix[i] = (unsigned char)(i & 0xff);
    D3D11_SUBRESOURCE_DATA init; init.pSysMem = pix; init.SysMemPitch = 256*4; init.SysMemSlicePitch = 0;

    for (unsigned c = 0; c < sizeof(cases)/sizeof(cases[0]); c++) {
        D3D11_TEXTURE2D_DESC td;
        ZeroMemory(&td, sizeof(td));
        td.Width = 256; td.Height = 256; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = cases[c].usage;
        td.BindFlags = cases[c].bind;
        td.MiscFlags = cases[c].misc;
        ID3D11Texture2D *t = NULL;
        HRESULT r = ID3D11Device_CreateTexture2D(dev, &td, cases[c].withInit ? &init : NULL, &t);
        printf("%-38s hr=0x%08lx %s\n", cases[c].name, (unsigned long)r, SUCCEEDED(r) ? "OK" : "FAIL");
        if (SUCCEEDED(r)) {
            IDXGIResource1 *r1 = NULL;
            HRESULT q = ID3D11Texture2D_QueryInterface(t, &IID_IDXGIResource1, (void**)&r1);
            printf("    QueryInterface(IDXGIResource1) hr=0x%08lx\n", (unsigned long)q);
            if (SUCCEEDED(q) && r1) {
                HANDLE h = NULL;
                HRESULT s = IDXGIResource1_CreateSharedHandle(r1, NULL,
                    DXGI_SHARED_RESOURCE_READ|DXGI_SHARED_RESOURCE_WRITE, NULL, &h);
                printf("    CreateSharedHandle hr=0x%08lx handle=%p\n", (unsigned long)s, (void*)h);
                IDXGIResource1_Release(r1);
            }
            ID3D11Texture2D_Release(t);
        }
    }
    return 0;
}
