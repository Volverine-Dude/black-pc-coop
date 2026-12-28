// On-disk cache of compiled shader bytecode (shadercache\ next to black.exe).
//
// The NV2A vertex/pixel programs are translated to HLSL and compiled with D3DCompile the first time a
// combination is drawn, which costs 20-30 ms per new effect in every session. This cache keeps the
// compiled bytecode across sessions: an entry is keyed by a hash of the exact HLSL text plus the
// compile settings, and stores that text too, so a hit is reused only on an exact text match.
#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <functional>

namespace xd3d {

// Compile `hlsl` with the first profile in `profiles` that succeeds (D3DCOMPILE_OPTIMIZATION_LEVEL2),
// or load the bytecode a previous session stored for the same text and settings.
// Returns true with the bytecode in `out`; false with the compiler message in `errors`.
bool compile_cached(const std::string &hlsl, const char *name, std::initializer_list<const char *> profiles,
                    std::vector<uint8_t> &out, std::string &errors);

// Building a big shader takes 1.5-4 s: the game stood still meanwhile (owner on -272: "theres as been hitches in the game").
// shader_job() has it built on another thread; the caller draws without it until it is there.
struct ShaderBuild {
    bool ok = false, sm3 = false, flat = false; // built; as shader model 3; in Wine's unrolled form
    int blood = 0;
    std::vector<uint8_t> code;
    std::string errors, notes; // notes: lines for the log
    float seconds = 0;
};
enum class JobWait { None, Wait, Early }; // Wait: stay until it is built (a level coming up); Early: nobody needs it yet (after the others)
// True: finished, the result in `out` (handed over once). False: still being built. `key` names the shader; `fn` runs on another thread.
bool shader_job(const std::string &key, std::function<void(ShaderBuild &)> fn, ShaderBuild &out, JobWait wait);
bool shader_job_known(const std::string &key); // asked for before and not handed over yet
int shader_jobs_open();                        // being built or waiting to be
bool shader_jobs_on();                         // BLACK_SHADER_JOBS=0 (tests): off, every shader built on the spot

} // namespace xd3d
