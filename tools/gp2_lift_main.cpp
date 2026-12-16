#include "../src/recomp/le_loader.h"
#include "../src/recomp/x86_lifter.h"

#include <cstdio>
#include <map>
#include <string>

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::printf("Usage: gp2_lift <path_to_GP2.EXE> <out_lifted.cpp>\n");
        return 1;
    }

    const std::string exe_path = argv[1];
    const std::string out_cpp = argv[2];

    gp2::recomp::LELoadedImage image;
    std::string err;
    if (!gp2::recomp::LELoader::LoadFromFile(exe_path, image, err)) {
        std::fprintf(stderr, "LELoader error: %s\n", err.c_str());
        return 2;
    }

    std::printf("Loaded LE: entry=0x%08X stack=0x%08X objects=%zu fixups=%u code_seeds=%zu\n",
                image.entry_linear_eip, image.stack_linear_esp,
                image.objects.size(), image.fixups.total_sites, image.code_fixup_targets.size());

    std::map<uint32_t, gp2::recomp::LiftedFunction> functions;
    gp2::recomp::LifterStats stats;
    gp2::recomp::X86StaticLifter::AnalyzeAndLift(image, functions, stats);

    std::printf("Lifted: functions=%u blocks=%u insns=%u interrupts=%u unknown_ops=%u\n",
                stats.functions_discovered, stats.basic_blocks_discovered,
                stats.instructions_decoded, stats.interrupts_found, stats.unknown_opcodes);

    if (!gp2::recomp::X86StaticLifter::EmitCppSource(functions, image, out_cpp, err)) {
        std::fprintf(stderr, "Emit error: %s\n", err.c_str());
        return 3;
    }

    std::printf("Wrote lifted C++ source to: %s\n", out_cpp.c_str());
    return 0;
}
