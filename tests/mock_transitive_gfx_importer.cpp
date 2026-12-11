#include <windows.h>
#include <d3d11.h>

// Minimal helper DLL with a real static PE import of `d3d11.dll!D3D11CreateDevice`
// whose own filename does NOT mention `d3d11`, used by Case 12G to verify that
// `EarlyObserver::Hook_LoadLibraryExW` observes transitive OS DLL dependencies.
extern "C" __declspec(dllexport) void* __cdecl mock_get_d3d11_create_addr(void) {
    return reinterpret_cast<void*>(&D3D11CreateDevice);
}
