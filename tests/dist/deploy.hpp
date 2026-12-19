// The repository's deploy/ tree, embedded in the test program, for the
// tests of Jolt's container image (DIST-009): its recipe deploy/jolt.build
// and the image's Dockerfile and directory archives. LayOutDeploy writes them into a test's workspace with
// stand-ins of what deploy/jolt.build requires from the repository's own
// recipes: jolt.cli, whose program is a copy of this test program (which
// acts as jolt under that name, tests/sandbox/helper.cpp) or a small file,
// and jolt.ca_bundle, a test certificate bundle.
#pragma once

#include "sandbox/helper.hpp"

#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jolt::testing::deploy {

inline constexpr char recipe[] = {
#embed "../../deploy/jolt.build"
    , 0};
inline constexpr char dockerfile[] = {
#embed "../../deploy/image/Dockerfile"
    , 0};
inline constexpr unsigned char baseTar[] = {
#embed "../../deploy/image/base.tar"
};
inline constexpr unsigned char stateTar[] = {
#embed "../../deploy/image/state.tar"
};
// The certificate bundle of the stand-in of jolt.ca_bundle.
inline const std::string Bundle = "-----BEGIN CERTIFICATE-----\nMIIBtest\n-----END CERTIFICATE-----";

inline const char* WorkspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// The stand-ins of rules/jolt.rules: host python3 as it defines it, the
// rule of jolt.cli's program (a copy of this test program with copy, or a
// small file) and rule.jolt.ca_bundle.
inline std::string StandInRules() {
    std::string bundle;
    for (char c : Bundle) bundle += c == '\n' ? std::string("\\n") : std::string(1, c);
    return std::format(R"(host jolttest

host python3 {{
  dirs = ["../lib/python3*"]
}}

rule test.program {{
  param copy: bool = false
  use host.jolttest
  switch copy {{
    case true {{
      job {{
        outputs = ["jolt"]
        run     = ["${{host.jolttest}}", "__jolt-test", "copy", "${{host.jolttest}}", "${{out}}/jolt"]
      }}
    }}
    case false {{
      job {{
        outputs = ["jolt"]
        run     = ["${{host.jolttest}}", "__jolt-test", "write", "${{out}}/jolt", "#!jolt stand-in"]
      }}
    }}
  }}
  export bin {{
    program = outputs("jolt")
  }}
}}

rule jolt.ca_bundle {{
  use host.jolttest
  job {{
    outputs = ["ca-certificates.crt"]
    run     = ["${{host.jolttest}}", "__jolt-test", "write", "${{out}}/ca-certificates.crt", "{}"]
  }}
  export ca_bundle {{
    file: path = outputs(".crt")[0]
  }}
}}
)",
                       bundle);
}

// A workspace at dir with deploy/ as the repository has it and the
// stand-ins; jolt.cli's program is a copy of this test program with
// program. HelperOnPath() must have put the test program on PATH as
// jolttest.
inline void LayOutDeploy(const std::string& dir, bool program = false) {
    WriteFile(Join(dir, "jolt.workspace"), WorkspaceText);
    WriteFile(Join(dir, "rules/stand-ins.rules"), StandInRules());
    WriteFile(Join(dir, "jolt.build"), std::format("task jolt.cli {{\n  use rule.test.program {{ copy = {} }}\n}}\n\ntask jolt.ca_bundle {{\n  use rule.jolt.ca_bundle\n}}\n",
                                                   program ? "true" : "false"));
    WriteFile(Join(dir, "deploy/jolt.build"), recipe);
    WriteFile(Join(dir, "deploy/image/Dockerfile"), dockerfile);
    WriteFile(Join(dir, "deploy/image/base.tar"), std::string_view(reinterpret_cast<const char*>(baseTar), sizeof baseTar));
    WriteFile(Join(dir, "deploy/image/state.tar"), std::string_view(reinterpret_cast<const char*>(stateTar), sizeof stateTar));
}

}  // namespace jolt::testing::deploy
