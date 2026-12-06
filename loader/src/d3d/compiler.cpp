// The HLSL compiler, found at run time (Windows 8 and newer): Windows 8.1 and 10 include d3dcompiler_47.dll, Windows
// 8.0 does not, so linking it stopped the port before it started there. Loading it lets the port also take an older
// d3dcompiler (46, or 43 from the DirectX End-User Runtime of June 2010; the port compiles vs_3_0 / ps_3_0, which
// they all support) and say what is missing instead of Windows' "DLL not found".
#include "d3d/compiler.h"

#include "common.h"

#include <cstring>
#include <vector>

namespace xd3d {
namespace {

pD3DCompile g_compile;
const char *g_name;

} // namespace

// owner (Linux, Steam Proton): "with the lighting ... at LOW or higher gets corrupted rendering". Under Wine the system's
// d3dcompiler_47 is Wine's own HLSL compiler, not Microsoft's - the lit shaders are the port's largest. The log now says
// which compiler file was taken, whether it is a Wine builtin, and the Wine version; a d3dcompiler_47.dll next to
// black.exe is taken first by its full path (Microsoft's 32-bit one copied there: the test, and the way round it).
bool compiler_load()
{
    if (g_compile) return true;
    static char path[MAX_PATH];
    std::string local, bundled;
    if (GetModuleFileNameA(nullptr, path, MAX_PATH)) {
        local = path;
        const size_t slash = local.find_last_of("\\/");
        const std::string dir = slash == std::string::npos ? std::string() : local.substr(0, slash + 1);
        local = dir + "d3dcompiler_47.dll";
        bundled = dir + "win7\\d3dcompiler_47.dll"; // the Windows 7 package's: only when the system has none (Wine keeps its own)
        if (GetFileAttributesA(local.c_str()) == INVALID_FILE_ATTRIBUTES) local.clear();
    }
    std::vector<std::string> names;
    if (!local.empty()) names.push_back(local);
    names.push_back("d3dcompiler_47.dll");
    if (!bundled.empty() && GetFileAttributesA(bundled.c_str()) != INVALID_FILE_ATTRIBUTES) names.push_back(bundled);
    for (const char *name : {"d3dcompiler_46.dll", "d3dcompiler_43.dll"}) names.push_back(name);
    typedef const char *(__cdecl * WineVersion)();
    const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    const WineVersion wine = ntdll ? (WineVersion)GetProcAddress(ntdll, "wine_get_version") : nullptr;
    for (const std::string &name : names) {
        HMODULE m = LoadLibraryA(name.c_str());
        if (!m) continue;
        if ((g_compile = (pD3DCompile)GetProcAddress(m, "D3DCompile"))) {
            static std::string kept;
            kept = name;
            g_name = kept.c_str();
            char file[MAX_PATH] = "?";
            GetModuleFileNameA(m, file, MAX_PATH);
            // Wine marks its own DLLs in the DOS stub: "Wine builtin DLL" at offset 0x40
            const bool builtin = memcmp((const char *)m + 0x40, "Wine builtin DLL", 16) == 0;
            logf("[d3d] HLSL compiler: %s (%s)%s%s%s", name.c_str(), file, wine ? " - Wine " : "", wine ? wine() : "",
                 builtin ? ", Wine's own compiler (its HLSL output can differ from Microsoft's)" : "");
            return true;
        }
    }
    return false;
}

HRESULT compile(LPCVOID src, SIZE_T size, LPCSTR name, const D3D_SHADER_MACRO *defines, ID3DInclude *include, LPCSTR entry,
                LPCSTR target, UINT flags1, UINT flags2, ID3DBlob **code, ID3DBlob **errors)
{
    if (!g_compile && !compiler_load()) return E_NOINTERFACE;
    return g_compile(src, size, name, defines, include, entry, target, flags1, flags2, code, errors);
}

} // namespace xd3d
