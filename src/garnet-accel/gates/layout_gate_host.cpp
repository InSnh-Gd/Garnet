// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host-twin driver executing garnetaccel::gate_compare over resolved KC vtables.
#include "garnetaccel_pure.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

namespace {

const char *verdict_str(garnetaccel::GateVerdict v) {
    switch (v) {
    case garnetaccel::kGateOk:               return "OK";
    case garnetaccel::kGateNull:             return "NULL";
    case garnetaccel::kGateSlotDiffers:      return "SLOT_DIFFERS";
    case garnetaccel::kGateOverrideOutside:  return "OVERRIDE_OUTSIDE";
    case garnetaccel::kGateNoTerminator:     return "NO_TERMINATOR";
    case garnetaccel::kGateFamilyNull:       return "FAMILY_NULL";
    case garnetaccel::kGateEmpty:            return "EMPTY";
    case garnetaccel::kGateOverrideIsFamily: return "OVERRIDE_IS_FAMILY";
    case garnetaccel::kGateFamilyLonger:     return "FAMILY_LONGER";
    }
    return "UNKNOWN";
}

bool read_u32(FILE *fp, uint32_t &out) {
    return fread(&out, sizeof(out), 1, fp) == 1;
}

bool read_u64(FILE *fp, uint64_t &out) {
    return fread(&out, sizeof(out), 1, fp) == 1;
}

} // namespace

int main(int argc, char **argv) {
    FILE *fp = stdin;
    if (argc == 2) {
        fp = fopen(argv[1], "rb");
        if (!fp) {
            fprintf(stderr, "layout_gate_host: cannot open %s\n", argv[1]);
            return 2;
        }
    } else if (argc > 2) {
        fprintf(stderr, "usage: layout_gate_host [input.bin]\n");
        return 2;
    }

    uint64_t textLo = 0u, textHi = 0u;
    uint32_t nClasses = 0u;
    if (!read_u64(fp, textLo) || !read_u64(fp, textHi) || !read_u32(fp, nClasses)) {
        fprintf(stderr, "layout_gate_host: truncated header\n");
        if (fp != stdin) fclose(fp);
        return 2;
    }

    uint32_t totalSlots = 0u;
    for (uint32_t c = 0u; c < nClasses; ++c) {
        uint32_t nameLen = 0u, nslots = 0u, novr = 0u;
        if (!read_u32(fp, nameLen) || nameLen == 0u || nameLen > 256u) {
            fprintf(stderr, "layout_gate_host: invalid class name length\n");
            if (fp != stdin) fclose(fp);
            return 2;
        }
        std::string leaf(nameLen, '\0');
        if (fread(&leaf[0], 1, nameLen, fp) != nameLen ||
            !read_u32(fp, nslots) || !read_u32(fp, novr) ||
            nslots > 4096u || novr > 4096u) {
            fprintf(stderr, "layout_gate_host: truncated class record %u\n", c);
            if (fp != stdin) fclose(fp);
            return 2;
        }

        std::vector<uint16_t> ovr(novr);
        if (novr > 0u && fread(ovr.data(), sizeof(uint16_t), novr, fp) != novr) {
            fprintf(stderr, "layout_gate_host: truncated override list for %s\n", leaf.c_str());
            if (fp != stdin) fclose(fp);
            return 2;
        }

        std::vector<uint64_t> rawOurs(static_cast<size_t>(nslots) + 1u);
        std::vector<uint64_t> rawFam(static_cast<size_t>(nslots) + 1u);
        if (fread(rawOurs.data(), sizeof(uint64_t), rawOurs.size(), fp) != rawOurs.size() ||
            fread(rawFam.data(), sizeof(uint64_t), rawFam.size(), fp) != rawFam.size()) {
            fprintf(stderr, "layout_gate_host: truncated vtable data for %s\n", leaf.c_str());
            if (fp != stdin) fclose(fp);
            return 2;
        }

        std::vector<uintptr_t> ours(rawOurs.size());
        std::vector<uintptr_t> fam(rawFam.size());
        for (size_t i = 0u; i < rawOurs.size(); ++i) {
            ours[i] = static_cast<uintptr_t>(rawOurs[i]);
            fam[i] = static_cast<uintptr_t>(rawFam[i]);
        }

        const garnetaccel::GateResult res = garnetaccel::gate_compare(
            ours.data(), fam.data(), nslots,
            novr > 0u ? ovr.data() : nullptr, novr,
            static_cast<uintptr_t>(textLo), static_cast<uintptr_t>(textHi));
        if (res.v != garnetaccel::kGateOk) {
            printf("FAIL %s verdict=%s(%u) slot=%u ours=0x%llx fam=0x%llx\n",
                   leaf.c_str(), verdict_str(res.v), static_cast<unsigned>(res.v),
                   res.slot, static_cast<unsigned long long>(res.ours),
                   static_cast<unsigned long long>(res.fam));
            if (fp != stdin) fclose(fp);
            return 1;
        }
        totalSlots += res.compared;
    }

    if (fp != stdin) fclose(fp);
    printf("ALL MATCH: %u classes, %u slots compared\n", nClasses, totalSlots);
    return 0;
}
