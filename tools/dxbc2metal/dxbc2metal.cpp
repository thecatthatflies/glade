// dxbc2metal: translate one DXBC (Direct3D 11) shader blob to Metal Shading Language using
// Unity's HLSLcc, and record HLSLcc's reflection callbacks (Metal buffer/texture/sampler
// slots, constant-buffer layouts, vertex inputs) as JSON next to the output. Unity's own
// Mac pipeline builds a Metal subprogram's parameter tables from these same callbacks.
// usage: dxbc2metal in.dxbc out.metal      (writes out.metal and out.metal.json)
#include "hlslcc.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <sstream>
#include <vector>

static std::string esc(const std::string &s) {
    std::string o;
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; }
    return o;
}

struct Refl : HLSLccReflection {
    std::ostringstream inputs, cbs, consts, cb_bind, tex, buf, diag;
    void OnDiagnostics(const std::string &e, int line, bool isError) override {
        diag << (diag.tellp() ? "," : "") << "{\"line\":" << line << ",\"error\":" << (isError ? "true" : "false")
             << ",\"text\":\"" << esc(e) << "\"}";
    }
    void OnInputBinding(const std::string &name, int bindIndex) override {
        inputs << (inputs.tellp() ? "," : "") << "{\"name\":\"" << esc(name) << "\",\"index\":" << bindIndex << "}";
    }
    bool OnConstantBuffer(const std::string &name, size_t size, size_t members) override {
        if (cbs.tellp()) cbs << "]},";
        cbs << "{\"name\":\"" << esc(name) << "\",\"size\":" << size << ",\"members\":" << members << ",\"vars\":[";
        first_const = true;
        return true;
    }
    bool OnConstant(const std::string &name, int offset, SHADER_VARIABLE_TYPE t, int rows, int cols, bool isMatrix,
                    int arraySize, bool isUsed) override {
        cbs << (first_const ? "" : ",") << "{\"name\":\"" << esc(name) << "\",\"offset\":" << offset << ",\"type\":" << (int)t
            << ",\"rows\":" << rows << ",\"cols\":" << cols << ",\"matrix\":" << (isMatrix ? "true" : "false")
            << ",\"array\":" << arraySize << ",\"used\":" << (isUsed ? "true" : "false") << "}";
        first_const = false;
        return true;
    }
    void OnConstantBufferBinding(const std::string &name, int bindIndex) override {
        cb_bind << (cb_bind.tellp() ? "," : "") << "{\"name\":\"" << esc(name) << "\",\"index\":" << bindIndex << "}";
    }
    void OnTextureBinding(const std::string &name, int bindIndex, int samplerIndex, bool ms, HLSLCC_TEX_DIMENSION dim, bool uav) override {
        tex << (tex.tellp() ? "," : "") << "{\"name\":\"" << esc(name) << "\",\"index\":" << bindIndex << ",\"sampler\":" << samplerIndex
            << ",\"multisampled\":" << (ms ? "true" : "false") << ",\"dim\":" << (int)dim << ",\"uav\":" << (uav ? "true" : "false") << "}";
    }
    void OnBufferBinding(const std::string &name, int bindIndex, bool uav) override {
        buf << (buf.tellp() ? "," : "") << "{\"name\":\"" << esc(name) << "\",\"index\":" << bindIndex << ",\"uav\":" << (uav ? "true" : "false") << "}";
    }
    std::string json() {
        std::string c = cbs.str(); if (!c.empty()) c += "]}";
        return "{\"inputs\":[" + inputs.str() + "],\"cbuffers\":[" + c + "],\"cbuffer_bindings\":[" + cb_bind.str() +
               "],\"textures\":[" + tex.str() + "],\"buffers\":[" + buf.str() + "],\"diagnostics\":[" + diag.str() + "]}";
    }
    bool first_const = true;
};

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s in.dxbc out.metal\n", argv[0]); return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<char> blob((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    GlExtensions ext{}; HLSLccSamplerPrecisionInfo prec; Refl refl; GLSLShader out;
    GLSLCrossDependencyData deps;
    int ok = TranslateHLSLFromMem(blob.data(), HLSLCC_FLAG_UNIFORM_BUFFER_OBJECT, LANG_METAL, &ext, &deps, prec, refl, &out);
    if (!ok) { fprintf(stderr, "HLSLcc failed on %s\n", argv[1]); return 1; }
    std::ofstream(argv[2]) << out.sourceCode;
    std::ofstream(std::string(argv[2]) + ".json") << refl.json();
    printf("ok: %s -> %s (%zu chars of Metal)\n", argv[1], argv[2], out.sourceCode.size());
    return 0;
}
