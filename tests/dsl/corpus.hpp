// Recipe snippets from the approved requirements, as test input.
#pragma once

namespace jolt::dsl::corpus {

struct Snippet {
    const char* path;
    const char* text;
};

inline const Snippet snippets[] = {
    {"jolt.workspace", R"(workspace { default_config = linux-amd64-gcc }
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc14"
}
config cortex-m4-gcc {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  board     = "stm32f4"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)"},
    {"rules/toolchains.rules", R"(toolchain gcc14 : gcc { version = "14" }
toolchain gcc13 : gcc { version = "13" }
toolchain go123 : go { version = "1.23" }
toolchain poky : gcc { task = poky_sdk }
toolchain gcc13x : gcc13 { cxx = "/opt/gcc-13/bin/g++" }
)"},
    {"jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  exclude        = ["third_party"]
  rules          = "build/rules"
  cache { url = "https://cache.example:9090" }
  scheduler { url = "https://sched.example:9091" }
}
)"},
    {"build/rules/pb.rules", R"(rule pb {
  param protos: list<path>
  tool protoc = task protoc@exec
  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
      run     = ["${protoc}", "--cpp_out=${out}", p]
    }
  }
  provides cxx.sources += outputs(".pb.cc")
  provides cxx.headers += outputs(".pb.h")
}
)"},
    {"net/jolt.build", R"(component net {
  use class.cxx_component
  use class.clang_tidy { defines += ["TIDY"] }
  sources = glob("src/*.cpp")
  defines = ["NET_STATIC"]
}
)"},
    {"net/jolt.build", R"(task net {
  use rule.cxx.library
  cxx.sources = glob("src/**/*.cpp")
  cxx.defines = ["NET_STATIC"]

  file "src/fast_path.cpp" {
    cxx.defines += ["NET_FAST"]
    cxx.flags   += ["-O3"]
  }
  file "src/legacy/*.cpp" { cxx.defines += ["LEGACY_API"] }
}
)"},
    {"nng/jolt.build", R"(task nng {
  param tls: bool = false
  use rule.cmake
  switch tls {
    case true {
      requires      += [mbedtls]
      cmake.options += ["NNG_ENABLE_TLS=ON"]
    }
    case false { cmake.options += ["NNG_ENABLE_TLS=OFF"] }
  }
  switch config.os {
    case "windows" { cmake.libs += ["ws2_32"] }
    case "linux", "macos" { cmake.libs += ["pthread"] }
  }
}
)"},
    {"build/rules/lto.rules", R"(rule lto_link {
  param objects: list<path>
  job {
    inputs  = objects
    outputs = ["app"]
    resources {
      cpus   = 8
      memory = 12 GiB
    }
    run = ["g++", "-flto=${cpus}", "-o", "${out}/app"] + objects
  }
}
)"},
    {"app/jolt.build", R"(task app {
  use rule.cxx.executable
  resources { memory = 1 GiB }
  resources cxx.link {
    memory = 16 GiB
    cpus   = 4
  }
}
)"},
    {"build/rules/hosts.rules", R"(host python3 {
  switch config.os {
    case "linux" { dirs = ["/usr/lib/python3.12"] }
    case "macos" { dirs = ["/opt/homebrew/lib/python3.12"] }
  }
}
rule codegen {
  param script: path
  use host.python3
  job {
    inputs  = [script]
    outputs = ["gen.h"]
    run     = ["${host.python3}", script, "${out}/gen.h"]
  }
}
)"},
    {"sdk/jolt.build", R"(task poky_sdk {
  export toolchain {
    kind    = "gcc"
    cc      = "sdk/bin/aarch64-poky-linux-gcc"
    sysroot = "sdk/sysroots/cortexa53-poky-linux"
  }
  export env {
    PATH                  += ["${root}/sdk/bin"]
    PKG_CONFIG_SYSROOT_DIR = "${root}/sdk/sysroots/cortexa53-poky-linux"
  }
}
)"},
    {"gen/jolt.build", R"(task gen {
  param n: string = ""
  requires = [gen { n = "${n}x" }]
}
task default { requires = [app] }
)"},
    {"lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  export headers {
    incpaths = ["include"]
    defines  = ["LIB_API=1"]
  }
}
)"},
    {"app/jolt.build", R"(override task zlib.src {
  http.url    = "https://example.org/zlib-1.3.1.tar.gz"
  http.sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
}

override task zlib { cmake.options += ["ZLIB_COMPAT=ON"] }
)"},
};

}  // namespace jolt::dsl::corpus
