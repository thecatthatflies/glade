// dxbc2metal: translate one DXBC (Direct3D 11) shader blob to Metal Shading Language
// using Unity's HLSLcc. Smoke-test tool for the Wisps port.
// usage: dxbc2metal in.dxbc out.metal
#include "hlslcc.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s in.dxbc out.metal\n", argv[0]); return 2; }
    std::ifstream in(argv[1], std::ios::binary);
    std::vector<char> blob((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    GlExtensions ext{}; HLSLccSamplerPrecisionInfo prec; HLSLccReflection refl; GLSLShader out;
    GLSLCrossDependencyData deps;
    int ok = TranslateHLSLFromMem(blob.data(), HLSLCC_FLAG_UNIFORM_BUFFER_OBJECT, LANG_METAL, &ext, &deps, prec, refl, &out);
    if (!ok) { fprintf(stderr, "HLSLcc failed on %s\n", argv[1]); return 1; }
    std::ofstream(argv[2]) << out.sourceCode;
    printf("ok: %s -> %s (%zu chars of Metal)\n", argv[1], argv[2], out.sourceCode.size());
    return 0;
}
