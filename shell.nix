# A shell with what the new Jolt needs to build Jolt (jolt.workspace): GCC 16,
# which C++26 with static reflection needs (ADR-0001), targeting musl so that
# Jolt's programs link fully statically (ADR-0016), the system libraries of
# rules/system.rules as static musl libraries (DSL-018), among them mimalloc,
# which replaces musl's malloc in Jolt's programs (ADR-0016), cmake, ninja and
# meson, which the tests of rule.cmake and rule.meson run (CMAKE-001,
# MESON-001), rustc, cargo and a glibc gcc for the tests of the Rust rules
# (RUST-001), protoc, which generates C++ from the contracts' .proto files
# (rules/jolt.rules, ADR-0010), and protoc's plugins and static protobuf and
# gRPC libraries, for the tests of rule.protobuf.cxx, rule.protobuf.go and
# rule.protobuf.rust (PROTO-001, PROTO-002, PROTO-003), flatc with the
# FlatBuffers runtimes for C++, Go and Rust, for the tests of
# rule.flatbuffers.cxx, rule.flatbuffers.go and rule.flatbuffers.rust
# (FLATBUF-001), and go, which the tests of the Go rules and of
# rule.protobuf.go and rule.flatbuffers.go build with (GO-001, PROTO-002,
# FLATBUF-001), autoconf, automake, libtool, m4 and perl, which the
# tests of rule.autotools run (AUTOTOOLS-001), and zig 0.14, which the tests
# of the Zig rules build with (ZIG-001, ZIG-002).
#
#   nix-shell
#   artifacts/jolt/bin/jolt build
#
# nixpkgs is pinned to a nixos-unstable commit that has GCC 16.2.0. The
# compiler is native musl (pkgsMusl), so gcc and g++ are on PATH unprefixed.
# cache.nixos.org has none of the musl packages: the first nix-shell builds
# GCC and the libraries from source, once per pin.
let
  nixpkgs = builtins.fetchTarball {
    url = "https://github.com/NixOS/nixpkgs/archive/2786a2a72088ecf32aea5b3ec52099e6a7cff78f.tar.gz";
    sha256 = "0fm3lxj743j3ksdhs31lb2sn9bkix3kvam2qb4hc8ipr2yzmbxbz";
  };
  pkgs = import nixpkgs { };
  musl = pkgs.pkgsMusl;

  # Static libraries only, so that a system library resolves to lib<name>.a
  # (DSL-018) and -static links it.
  liburing = musl.liburing.overrideAttrs (old: {
    postInstall = builtins.replaceStrings [ "liburing*.a" ] [ "liburing*.so*" ] old.postInstall;
  });
  openssl = musl.openssl.override { static = true; };
  zlib = musl.zlib.override { shared = false; };
  # Configured and built with the glibc cmake and ninja of the binary cache:
  # musl builds of them need Python for musl, whose tzdata's checks fail.
  gtest = (musl.gtest.override { static = true; }).overrideAttrs (old: {
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
  });
  # mimalloc, which Jolt's programs link in place of musl's malloc
  # (ADR-0016): the static library only, built with the same glibc tools.
  mimalloc = musl.mimalloc.overrideAttrs (old: {
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
    cmakeFlags = old.cmakeFlags ++ [ "-DMI_BUILD_SHARED=OFF" ];
  });

  # protobuf and gRPC for C++ as static musl libraries, with the abseil, re2
  # and c-ares they link, so that the tests of rule.protobuf.cxx compile the
  # generated code and link it end to end (PROTO-001): the versions of the
  # binary cache's protoc and grpc_cpp_plugin below, built for C++20, the
  # default std of rule.cxx.library (CXX-002), as abseil's ABI depends on it.
  # Their pkg-config files are on PKG_CONFIG_PATH (shellHook), for
  # syslib <name> { pkgconfig = "<module>" } (PKGCONFIG-002).
  static = drv: extraFlags: drv.overrideAttrs (old: {
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
    cmakeFlags = (old.cmakeFlags or [ ]) ++ [ "-DCMAKE_CXX_STANDARD=20" ] ++ extraFlags;
    doCheck = false;
    doInstallCheck = false;
  });
  abseil = static (musl.abseil-cpp_202608.override { static = true; inherit gtest; }) [ ];
  protobuf = static (musl.protobuf.override {
    enableShared = false;
    abseil-cpp = abseil;
    inherit gtest zlib;
  }) [ "-Dprotobuf_BUILD_TESTS=OFF" ];
  re2 = (static (musl.re2.override { abseil-cpp = abseil; }) [ ]).overrideAttrs (old: {
    buildInputs = [ ];
    propagatedBuildInputs = [ abseil ];
    cmakeFlags = [ "-DRE2_BUILD_TESTING=OFF" "-DBUILD_SHARED_LIBS=OFF" "-DCMAKE_CXX_STANDARD=20" ];
  });
  cares = static musl.c-ares [ "-DCARES_SHARED=OFF" "-DCARES_STATIC=ON" ];
  grpc = (static (musl.grpc.override {
    abseil-cpp = abseil;
    c-ares = cares;
    inherit protobuf re2 openssl zlib;
  }) [ ]).overrideAttrs (old: {
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja musl.pkg-config ];
    cmakeFlags = (builtins.filter (f: f != "-DBUILD_SHARED_LIBS=ON") old.cmakeFlags) ++ [ "-DBUILD_SHARED_LIBS=OFF" ];
  });
  # gRPC's .pc files name the libraries a static link also needs (upb's,
  # address_sorting, c-ares, re2) only in Libs.private and Requires.private,
  # which --libs leaves out (PKGCONFIG-002): copies of them that name them
  # in Libs and Requires, as gRPC is static only here.
  grpcPkgConfig = pkgs.runCommand "grpc-static-pkgconfig" { } ''
    mkdir -p $out
    for pc in ${grpc.dev}/lib/pkgconfig/*.pc; do
      libs=$(sed -n 's/^Libs.private: *//p' $pc)
      reqs=$(sed -n 's/^Requires.private: *//p' $pc)
      sed -e '/^Libs.private:/d' -e '/^Requires.private:/d' \
          -e "s|^Libs: \(.*\)|Libs: \1 $libs|" \
          -e "s|^Requires: \(.*\)|Requires: \1 $reqs|" $pc > $out/$(basename $pc)
    done
  '';
  protoPkgConfig = builtins.concatStringsSep ":" ((map (p: "${p}/lib/pkgconfig") [
    abseil.dev or abseil
    protobuf.dev
    re2.dev
    cares.dev
    openssl.dev
  ]) ++ [ "${grpcPkgConfig}" "${zlib.dev}/share/pkgconfig" ]);

  # The codecs of the archives Jolt unpacks and writes (DOWNLOAD-001,
  # DOCKER-001), through go++'s x/zstd, x/lz4, x/xz and compress/bzip2:
  # static libraries only, the cmake ones configured with the binary
  # cache's glibc cmake, as gtest is.
  zstd = (musl.zstd.override { static = true; doCheck = false; buildContrib = false; }).overrideAttrs (old: {
    nativeBuildInputs = [ pkgs.cmake ];
  });
  lz4 = musl.lz4.overrideAttrs (old: {
    nativeBuildInputs = [ pkgs.cmake ];
    cmakeFlags = (old.cmakeFlags or [ ]) ++ [ "-DBUILD_SHARED_LIBS=OFF" "-DBUILD_STATIC_LIBS=ON" ];
  });
  xz = musl.xz.override { enableStatic = true; };
  bzip2 = (musl.bzip2.override { enableStatic = true; enableShared = false; }).overrideAttrs (old: {
    postInstall = "";
  });

  # meson on the minimal Python with zlib linked in statically, so that its
  # modules link nothing but glibc and libgcc. A job's sandbox lets meson's
  # interpreter read its own libraries, but not those that the full Python's
  # modules load (binascii's zlib), which were readable only while the
  # shell's zlib was that same glibc zlib (MESON-001). meson's packages are
  # the binary cache's build.
  python = pkgs.python3Minimal.overrideAttrs (old: {
    buildInputs = old.buildInputs ++ [ (pkgs.zlib.override { shared = false; }) ];
  });
  meson = pkgs.runCommand "meson-${pkgs.meson.version}-python3-minimal" { } ''
    mkdir -p $out/bin $out/lib
    cp -r ${pkgs.meson}/lib/python3* $out/lib/
    chmod -R u+w $out/lib
    site=$(echo $out/lib/python3*/site-packages)
    cat > $out/bin/meson <<EOF
    #!${python}/bin/python3
    import sys
    sys.path.insert(0, "$site")
    from mesonbuild.mesonmain import main
    sys.exit(main())
    EOF
    chmod +x $out/bin/meson
  '';

  # The tools the tests run are separate programs: glibc builds from the
  # binary cache will do. Only their programs go on PATH, so that their
  # libraries and headers stay out of the compiler's flags. jolt.verify's
  # googletest.hosts (jolt.build) also needs nix-store, which reads this
  # machine's store database read-only in a job's sandbox: the build's
  # environment is this shell's, dumped with nix-shell --pure (DIST-005), so
  # it comes from here rather than from the machine. git and git-lfs, which
  # rule.git runs and its tests serve repositories with (DOWNLOAD-002), too.
  # ccache's masquerade directory: gcc, g++, cc and c++ that are ccache,
  # which then runs the next compiler of that name on PATH. build.jolt puts
  # it first on PATH for legacy Jolt's builds only (ADR-0015), so CC and CXX
  # stay plain command names that configure scripts take as they are.
  ccacheBin = pkgs.runCommand "jolt-ccache-bin" { } ''
    mkdir -p $out/bin
    for c in gcc g++ cc c++; do ln -s ${pkgs.ccache}/bin/ccache $out/bin/$c; done
  '';

  # rustc, its rustdoc and cargo, which the tests of rule.rust.executable and
  # rule.rust.test build with (RUST-001, RUST-002): the binary cache's rustc
  # that runs on glibc and has the standard libraries of the targets
  # x86_64-unknown-linux-gnu and x86_64-unknown-linux-musl. A Rust program
  # links with its configuration's C/C++ toolchain: the shell's gcc for musl,
  # and the glibc gcc for gnu, on PATH as x86_64-unknown-linux-gnu-gcc and
  # x86_64-unknown-linux-gnu-g++ (its g++ is also beside the gcc that name
  # links to). Build scripts and procedural
  # macros, which run on the machine, link with a toolchain for rustc's host
  # triple, x86_64-unknown-linux-gnu: that glibc gcc, which a workspace names
  # with host_toolchain when the musl target cross-compiles (RUST-001 rule 8,
  # DSL-011). Jolt runs the rustdoc beside rustc for doc tests (RUSTDOC).
  rustc = pkgs.pkgsCross.musl64.buildPackages.rustc;

  # go, which the tests of rule.go.executable and rule.go.test (GO-001) and
  # the Go end-to-end tests of rule.protobuf.go and rule.flatbuffers.go
  # (PROTO-002, FLATBUF-001) build with: the binary cache's go, with gofmt.

  # The Rust protobuf runtime prost, which the code that protoc-gen-prost
  # generates uses, for the tests of rule.protobuf.rust (PROTO-003): the
  # .crate files that tests/protobuf/prost/Cargo.lock locks, fetched from
  # crates.io by their checksums, with that Cargo.lock and its Cargo.toml.
  # The tests serve the crates from their registry.
  testCrates = name: lock: toml: pkgs.runCommand name { } (''
    mkdir -p $out/crates
    cp ${lock} $out/Cargo.lock
    cp ${toml} $out/Cargo.toml
  '' + builtins.concatStringsSep "" (map (p: ''
    cp ${pkgs.fetchurl {
      name = "${p.name}-${p.version}.crate";
      url = "https://static.crates.io/crates/${p.name}/${p.name}-${p.version}.crate";
      sha256 = p.checksum;
    }} $out/crates/${p.name}-${p.version}.crate
  '') (builtins.filter (p: p ? checksum) (builtins.fromTOML (builtins.readFile lock)).package)));
  prostCrates = testCrates "jolt-test-prost-crates" ./tests/protobuf/prost/Cargo.lock ./tests/protobuf/prost/Cargo.toml;

  # FlatBuffers (FLATBUF-001): the binary cache's flatc (in tools below),
  # and its runtimes at its version. For C++ the headers only, which the
  # generated code needs, through a pkg-config module flatbuffers that names
  # no library (PKGCONFIG-002); for Go the source of
  # github.com/google/flatbuffers, which the tests of rule.flatbuffers.go
  # serve from their module proxy; for Rust the crate flatbuffers with what
  # tests/flatbuffers/crate/Cargo.lock locks, which the tests of
  # rule.flatbuffers.rust serve from their registry.
  flatbuffersPkgConfig = pkgs.writeTextDir "flatbuffers.pc" ''
    Name: flatbuffers
    Description: FlatBuffers headers
    Version: ${pkgs.flatbuffers.version}
    Cflags: -I${pkgs.flatbuffers}/include
  '';
  flatbuffersCrates = testCrates "jolt-test-flatbuffers-crates" ./tests/flatbuffers/crate/Cargo.lock ./tests/flatbuffers/crate/Cargo.toml;

  # pytest 8.3.5 and the packages it requires on Linux, as the wheels PyPI
  # serves, fetched by their sha256, for the tests of the python toolchain's
  # packages and rule.pytest (PYTHON-001, PYTHON-002), which serve them
  # from their package index. They are pure Python (py3-none-any).
  pytestWheels = pkgs.runCommand "jolt-test-pytest-wheels" { } (''
    mkdir -p $out
  '' + builtins.concatStringsSep "" (map (w: ''
    cp ${pkgs.fetchurl { name = w.file; url = w.url; sha256 = w.sha256; }} $out/${w.file}
  '') [
    { file = "pytest-8.3.5-py3-none-any.whl"; sha256 = "c69214aa47deac29fad6c2a4f590b9c4a9fdb16a403176fe154b79c0b4d4d820";
      url = "https://files.pythonhosted.org/packages/30/3d/64ad57c803f1fa1e963a7946b6e0fea4a70df53c1a7fed304586539c2bac/pytest-8.3.5-py3-none-any.whl"; }
    { file = "iniconfig-2.0.0-py3-none-any.whl"; sha256 = "b6a85871a79d2e3b22d2d1b94ac2824226a63c6b741c88f7ae975f18b6778374";
      url = "https://files.pythonhosted.org/packages/ef/a6/62565a6e1cf69e10f5727360368e451d4b7f58beeac6173dc9db836a5b46/iniconfig-2.0.0-py3-none-any.whl"; }
    { file = "packaging-24.2-py3-none-any.whl"; sha256 = "09abb1bccd265c01f4a3aa3f7a7db064b36514d2cba19a2f694fe6150451a759";
      url = "https://files.pythonhosted.org/packages/88/ef/eb23f262cca3c0c4eb7ab1933c3b1f03d021f2c48f54763065b6f0e321be/packaging-24.2-py3-none-any.whl"; }
    { file = "pluggy-1.5.0-py3-none-any.whl"; sha256 = "44e1ad92c8ca002de6377e165f3e0f1be63266ab4d554740532335b9d75ea669";
      url = "https://files.pythonhosted.org/packages/88/5f/e351af9a41f866ac3f1fac4ca0613908d9a41741cfcf2228f4ad853b697d/pluggy-1.5.0-py3-none-any.whl"; }
  ]));

  tools = pkgs.runCommand "jolt-host-tools" { } ''
    mkdir -p $out/bin
    for p in ${pkgs.cmake} ${pkgs.ninja} ${meson} ${pkgs.protobuf} ${pkgs.git} ${pkgs.git-lfs} ${pkgs.protoc-gen-go} ${pkgs.protoc-gen-go-grpc} ${pkgs.protoc-gen-prost} ${pkgs.protoc-gen-tonic} ${pkgs.flatbuffers} ${pkgs.go}; do
      ln -s $p/bin/* $out/bin/
    done
    ln -s ${pkgs.grpc}/bin/grpc_cpp_plugin $out/bin/
    for p in ${pkgs.autoconf} ${pkgs.automake} ${pkgs.libtool} ${pkgs.gnum4}; do
      ln -s $p/bin/* $out/bin/
    done
    ln -s ${pkgs.perl}/bin/perl $out/bin/
    ln -s ${pkgs.nix}/bin/nix-store $out/bin/
    ln -s ${rustc}/bin/rustc ${rustc}/bin/rustdoc ${pkgs.cargo}/bin/cargo $out/bin/
    ln -s ${pkgs.zig_0_14}/bin/zig $out/bin/
    ln -s ${pkgs.gcc}/bin/gcc $out/bin/x86_64-unknown-linux-gnu-gcc
    ln -s ${pkgs.gcc}/bin/g++ $out/bin/x86_64-unknown-linux-gnu-g++
  '';
in
(musl.mkShell.override { stdenv = musl.gcc16Stdenv; }) {
  packages = [
    liburing
    openssl
    zlib
    gtest
    mimalloc
    zstd
    lz4
    xz
    bzip2
    tools
  ];
  # python3 for the projects the tests of rule.cmake and rule.meson build
  # (jolt.verify's googletest.hosts), last on PATH: in nix-shell the
  # machine's python3, which legacy Jolt runs on, stays ahead of it, and in
  # the pure shell that the new Jolt dumps (DIST-005) it is the only one.
  #
  # Legacy Jolt's builds compile through ccache (ADR-0015): build.jolt puts
  # JOLT_CCACHE_BIN (above) first on PATH. One cache for every checkout and
  # worktree, outside them; paths below the checkout are rewritten relative
  # and the working directory isn't hashed (-g puts it in the debug info), so
  # the same file in two worktrees, or a rebuild under another legacy Jolt
  # salt, is a hit. The new Jolt doesn't read these variables.
  shellHook = ''
    export PATH="$PATH:${pkgs.python3Minimal}/bin:${pkgs.ccache}/bin"
    export JOLT_CCACHE_BIN=${ccacheBin}/bin
    export CCACHE_DIR="''${CCACHE_DIR:-$HOME/.cache/ccache}"
    export CCACHE_BASEDIR="''${CCACHE_BASEDIR:-$PWD}"
    export CCACHE_NOHASHDIR=1 CCACHE_COMPILERCHECK=content
    export CCACHE_MAXSIZE="''${CCACHE_MAXSIZE:-20G}"
    export PKG_CONFIG_PATH="${protoPkgConfig}:${flatbuffersPkgConfig}''${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    # The source of the Go protobuf runtime, the module
    # google.golang.org/protobuf that protoc-gen-go's code imports, which the
    # tests of rule.protobuf.go serve from their module proxy (PROTO-002).
    export JOLT_TEST_GO_PROTOBUF=${pkgs.protoc-gen-go.src}
    export JOLT_TEST_GO_PROTOBUF_VERSION=v${pkgs.protoc-gen-go.version}
    # The crates of the Rust protobuf runtime prost with their Cargo.lock,
    # which the tests of rule.protobuf.rust serve from their registry
    # (PROTO-003).
    export JOLT_TEST_RUST_PROST=${prostCrates}
    # The FlatBuffers runtimes of flatc's version, for the tests of
    # rule.flatbuffers.go and rule.flatbuffers.rust (FLATBUF-001): the source
    # of github.com/google/flatbuffers, a module without go.mod (hence
    # +incompatible), and the crate flatbuffers with its Cargo.lock.
    export JOLT_TEST_GO_FLATBUFFERS=${pkgs.flatbuffers.src}
    export JOLT_TEST_GO_FLATBUFFERS_VERSION=v${pkgs.flatbuffers.version}+incompatible
    export JOLT_TEST_RUST_FLATBUFFERS=${flatbuffersCrates}
    # The wheels of pytest and what it requires, which the tests of the
    # python toolchain and rule.pytest serve from their package index
    # (PYTHON-001, PYTHON-002).
    export JOLT_TEST_PYTHON_PYTEST=${pytestWheels}
  '';
}
