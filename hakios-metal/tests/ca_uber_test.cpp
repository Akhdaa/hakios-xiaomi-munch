// Spec metal-ca-uber-variants: the RAM plug-in's use of CoreAnimation's uber fragment shader, as the pure functions of
// userland/src/hm_ca_uber.h and the stand-in rule of userland/src/hm_ca_label.h.
//
// Property 1 (Bug Condition, task 3; fails on the unfixed code):
//   C1  every fragment label runs A and B left out, and every library label the host reference proved, gets the uber
//       configuration task 1.2/1.3 decoded for it (fixtures/ca_uber_configs.hpp, label names and bytes only, U6);
//       the labels the map cannot express (U1: the uber shader itself, the cph colour-transform labels, Tvdk) are refused
//   S1  a label with the S1 destination is never stood in for by a label without it (uber/s1-check.md: the stand-in
//       writes into attachment 0 what the S1 label writes into attachment 1)
//   C2  a specialisation is keyed on the configuration's bytes 0-48 (49-51 are padding), and the known configurations
//       (run B's 49 distinct) are there to be specialised when the pipeline is made
//
// Property 2 (Preservation, task 4; passes on the unfixed code and after the fix):
//   every stand-in today's rule (H with ±S1, HM_CA_LABEL_HARMLESS_V1 below) gives that does not cross S is still given;
//   a buffer that is not a 52-byte uber configuration keeps its whole length as its key.
//
// SPDX-License-Identifier: MIT
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <cstring>
#include <set>
#include <string>
#include <vector>
#include "../../userland/src/hm_ca_label.h"
#include "../../userland/src/hm_ca_uber.h"
#include "fixtures/ca_frag_labels.hpp"
#include "fixtures/ca_uber_configs.hpp"
#include "hakios-metal/hakios_metal.h"
#include "test.hpp"

namespace {

// today's set H, before the S1 decision (metal-ca-reachability-pink task 5.1)
const char* const HM_CA_LABEL_HARMLESS_V1 = "+c -c +x -x +u -u -n +S1 -S1";

std::string hexOf(const uint8_t* b, size_t n) {
    std::string s;
    char t[3];
    for (size_t i = 0; i < n; i++) {
        snprintf(t, sizeof t, "%02x", b[i]);
        s += t;
    }
    return s;
}

// the library's 444 labels with the prefix, as the plug-in hands them to hm_ca_label_nearest (kept alive here)
const std::vector<std::string>& libraryNames() {
    static std::vector<std::string> names;
    if (names.empty()) {
        for (const char* l : fixtures::kCaFragLabels) names.push_back(std::string(HM_CA_LABEL_PREFIX) + l);
    }
    return names;
}

std::vector<const char*> library() {
    std::vector<const char*> v;
    for (const std::string& s : libraryNames()) v.push_back(s.c_str());
    return v;
}

// the S part of a label (without prefix): "S1" or ""
std::string sPart(const char* label) {
    const char* x = strstr(label, "X");
    const char* s = strstr(label, "S1");
    return s != nullptr && x != nullptr && s < x ? "S1" : "";
}

}  // namespace

TEST(ca_uber_c1_expressible_labels_get_their_configuration) {
    unsigned bad = 0;
    for (const auto& lc : ca_uber_fixtures::kExpressible) {
        uint8_t out[HM_CA_UBER_CONFIG_SIZE];
        const char* why = nullptr;
        const int ok = hm_ca_uber_config(lc.label, out, &why);
        const std::string got = ok ? hexOf(out, sizeof out) : std::string("refused: ") + (why ? why : "?");
        if (got != lc.hex) {
            if (bad++ < 8) fprintf(stderr, "  %s: %s, want %s\n", lc.label, got.c_str(), lc.hex);
        }
    }
    if (bad) fprintf(stderr, "  %u of %zu labels without their configuration\n", bad, sizeof ca_uber_fixtures::kExpressible / sizeof *ca_uber_fixtures::kExpressible);
    CHECK(bad == 0);
}

TEST(ca_uber_c1_missing_labels_are_drawn) {
    unsigned bad = 0;
    for (const char* l : ca_uber_fixtures::kMissing) {
        uint8_t out[HM_CA_UBER_CONFIG_SIZE];
        const char* why = nullptr;
        if (!hm_ca_uber_config(l, out, &why)) {
            fprintf(stderr, "  missing %s: refused (%s)\n", l, why ? why : "?");
            bad++;
        }
    }
    CHECK(bad == 0);
}

TEST(ca_uber_u1_inexpressible_labels_are_refused_with_a_reason) {
    for (const char* l : ca_uber_fixtures::kInexpressible) {
        uint8_t out[HM_CA_UBER_CONFIG_SIZE];
        const char* why = nullptr;
        const int ok = hm_ca_uber_config(l, out, &why);
        if (ok) fprintf(stderr, "  %s: drawn, want refused\n", l);
        CHECK(!ok && why != nullptr && why[0] != '\0');
    }
    // outside the grammar, and empty
    const char* junk[] = {"", "X", "TimgA2", "A9Xhf_Iqqq", "TimgA2Xhf_Isrc_Isrc_Isrc"};
    for (const char* l : junk) {
        uint8_t out[HM_CA_UBER_CONFIG_SIZE];
        const char* why = nullptr;
        CHECK(!hm_ca_uber_config(l, out, &why) && why != nullptr);
    }
}

TEST(ca_uber_s1_destination_is_never_dropped) {
    std::vector<const char*> lib = library();
    // every library label with S1, asked as if the library lacked it: the stand-in, if any, keeps S1
    unsigned crossed = 0, asked = 0;
    for (const std::string& wantName : libraryNames()) {
        const char* want = wantName.c_str();
        const char* spec = want + strlen(HM_CA_LABEL_PREFIX);
        if (sPart(spec) != "S1") continue;
        std::vector<const char*> without;
        for (const char* l : lib) if (strcmp(l, want) != 0) without.push_back(l);
        const char* why = nullptr;
        const char* given = hm_ca_label_nearest(want, without.data(), without.size(), HM_CA_LABEL_HARMLESS, HM_CA_LABEL_NEW, &why);
        asked++;
        if (given != nullptr && sPart(given + strlen(HM_CA_LABEL_PREFIX)) != "S1") {
            if (crossed++ < 6) fprintf(stderr, "  %s stood in for by %s\n", spec, given + strlen(HM_CA_LABEL_PREFIX));
        }
    }
    // run B's pair (uber/s1-check.md)
    const std::string asked1 = std::string(HM_CA_LABEL_PREFIX) + "TmuaA2S1Xhf_Ixrg_Isqr";
    const char* why = nullptr;
    const char* given = hm_ca_label_nearest(asked1.c_str(), lib.data(), lib.size(), HM_CA_LABEL_HARMLESS, HM_CA_LABEL_NEW, &why);
    if (given != nullptr && sPart(given + strlen(HM_CA_LABEL_PREFIX)) != "S1") {
        fprintf(stderr, "  TmuaA2S1Xhf_Ixrg_Isqr stood in for by %s\n", given + strlen(HM_CA_LABEL_PREFIX));
        crossed++;
    }
    fprintf(stderr, "  %u S1 labels asked, %u stood in for without S1\n", asked, crossed);
    CHECK(crossed == 0);
}

TEST(ca_uber_s1_label_missing_goes_through_the_uber_shader) {
    uint8_t out[HM_CA_UBER_CONFIG_SIZE];
    const char* why = nullptr;
    const int ok = hm_ca_uber_config("TmuaA2S1Xhf_Ixrg_Isqr", out, &why);
    CHECK(ok && out[37] == 1);
}

TEST(ca_uber_c2_key_is_bytes_0_to_48) {
    CHECK(hm_ca_uber_key_length(HM_CA_UBER_CONFIG_SIZE) == 49);
}

TEST(ca_uber_c2_known_configurations) {
    const unsigned n = hm_ca_uber_known_count();
    const unsigned want = sizeof ca_uber_fixtures::kRunBConfigs / sizeof *ca_uber_fixtures::kRunBConfigs;
    // run B's 49, and run D's 11 more (19 November: the configurations its uber draws asked for beyond run B's)
    CHECK(n == want + 11);
    std::set<std::string> have;
    for (unsigned i = 0; i < n; i++) {
        const uint8_t* c = hm_ca_uber_known(i);
        if (c != nullptr) have.insert(hexOf(c, 49));
    }
    unsigned found = 0;
    for (const char* h : ca_uber_fixtures::kRunBConfigs) found += have.count(h);
    CHECK(found == want);
}

// ---- Property 2: preservation ------------------------------------------------------------------------------------

TEST(ca_uber_p2_stand_ins_that_do_not_cross_s_are_kept) {
    std::vector<const char*> lib = library();
    // every library label asked as if it were missing (the stand-in rule's whole domain over the library)
    unsigned kept = 0, changed = 0, crossings = 0;
    for (const std::string& wantName : libraryNames()) {
        const char* want = wantName.c_str();
        std::vector<const char*> without;
        for (const char* l : lib) if (strcmp(l, want) != 0) without.push_back(l);
        const char *why1 = nullptr, *why2 = nullptr;
        const char* v1 = hm_ca_label_nearest(want, without.data(), without.size(), HM_CA_LABEL_HARMLESS_V1, HM_CA_LABEL_NEW, &why1);
        const char* now = hm_ca_label_nearest(want, without.data(), without.size(), HM_CA_LABEL_HARMLESS, HM_CA_LABEL_NEW, &why2);
        const char* spec = want + strlen(HM_CA_LABEL_PREFIX);
        const bool v1Crosses = v1 != nullptr && sPart(v1 + strlen(HM_CA_LABEL_PREFIX)) != sPart(spec);
        if (v1Crosses) {
            crossings++;
            continue;
        }
        if ((v1 == nullptr) != (now == nullptr) || (v1 != nullptr && strcmp(v1, now) != 0)) {
            if (changed++ < 6) fprintf(stderr, "  %s: was %s, now %s\n", spec, v1 ? v1 : "(left out)", now ? now : "(left out)");
        } else {
            kept++;
        }
    }
    fprintf(stderr, "  %u kept, %u S crossings (allowed to change), %u changed\n", kept, crossings, changed);
    CHECK(changed == 0);
}

TEST(ca_uber_p2_other_buffers_keep_their_whole_length) {
    const unsigned lengths[] = {4, 16, 32, 48, 51, 53, 64, 128, 256};
    for (unsigned n : lengths) CHECK(hm_ca_uber_key_length(n) == n);
}

// ---- D2 (a) with the compiler: the uber module compiled for each missing label's configuration ------------------------
// Needs MESA=1 and the ignored module dump (logs/munch-metal/coreanimation/reachability/modules: Apple's bitcode, never
// committed); skips without them. Each missing label's configuration through hakios_metal_program_new_bitcode_known with
// the uber's own vertex stage: it compiles to a small fraction of the general program (31,040 words). The specialised
// stage still declares buffer 0, so the plug-in binds the configuration there from the pipeline state at every draw.

namespace {
std::vector<uint8_t> readModule(const char* name) {
    std::ifstream f(std::string("../logs/munch-metal/coreanimation/reachability/modules/") + name, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
}  // namespace

TEST(ca_uber_d2a_missing_labels_compile_for_their_configuration) {
    if (!hakios_metal_has_compiler()) {
        std::printf("       (no compiler in this build: the uber pipelines were not compiled)\n");
        return;
    }
    const std::vector<uint8_t> vs = readModule("com.apple.coreanimation.vert.VfxXgh.bc");
    const std::vector<uint8_t> a2 = readModule("com.apple.coreanimation.frag.A2Xghfc.bc");
    if (vs.empty() || a2.empty()) {
        std::printf("       (no module dump: the uber pipelines were not compiled)\n");
        return;
    }
    std::vector<const char*> labels(std::begin(ca_uber_fixtures::kMissing), std::end(ca_uber_fixtures::kMissing));
    labels.push_back("TmuaA2S1Xhf_Ixrg_Isqr");
    unsigned compiled = 0, maxWords = 0, declaring = 0;
    for (const char* l : labels) {
        uint8_t cfg[HM_CA_UBER_CONFIG_SIZE];
        const char* why = nullptr;
        CHECK(hm_ca_uber_config(l, cfg, &why) && hm_ca_uber_module(l) == 2);
        hakios_metal_program* p = hakios_metal_program_new_bitcode_known(vs.data(), vs.size(), nullptr, 0, a2.data(), a2.size(), nullptr, 0,
                                                                         80 /* BGRA8Unorm */, 0, cfg, sizeof cfg);
        if (p == nullptr) {
            std::fprintf(stderr, "  %s: %s\n", l, hakios_metal_error());
            CHECK(p != nullptr);
            continue;
        }
        bool readsConfig = false;
        for (unsigned i = 0; i < hakios_metal_program_resource_count(p, 1); i++) {
            unsigned kind, index, size;
            if (hakios_metal_program_resource(p, 1, i, &kind, &index, &size) == 0 && kind == HAKIOS_METAL_RESOURCE_CONSTANT_BUFFER && index == 0) readsConfig = true;
        }
        const unsigned words = hakios_metal_program_stage_words(p, 1);
        declaring += readsConfig;
        CHECK(words > 0 && words < 4096);
        if (words > maxWords) maxWords = words;
        compiled++;
        hakios_metal_program_free(p);
    }
    std::fprintf(stderr, "  %u of %zu uber pipelines compiled, the largest fragment stage %u words, %u declaring buffer 0\n", compiled, labels.size(),
                 maxWords, declaring);
    CHECK(compiled == labels.size());
}
