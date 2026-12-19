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
# tests of rule.autotools run (AUTOTOOLS-001), zig 0.14, which the tests
# of the Zig rules build with (ZIG-001, ZIG-002), and LLVM's clang-cl,
# lld-link and llvm-lib with the msvc CRT and Windows SDK that xwin
# downloads, for the tests of an msvc toolchain from a task (DSL-016,
# CXX-004), doxygen and graphviz's dot, which the tests of rule.doxygen
# run (DOCS-002), helm and kustomize, which the tests of the Kubernetes
# rules run (K8S-002, K8S-003), a JDK 21 with the JUnit Platform console launcher's
# jar, for the tests of the java toolchain and the Java rules (JAVA-001 to
# JAVA-004), the .NET 8 SDK, which the tests of the .NET rules build
# with (DOTNET-001 to DOTNET-003), and clang-format, ShellCheck, Ruff and
# rustfmt, which the tests of rule.lint run (LINT-001); building the shell accepts Microsoft's
# license for the msvc CRT and the Windows SDK.
#
#   nix-shell
#   artifacts/jolt/bin/jolt build
#
# nixpkgs is pinned to a nixos-unstable commit that has GCC 16.2.0. The
# compiler is native musl (pkgsMusl), so gcc and g++ are on PATH unprefixed.
# cache.nixos.org has none of the musl packages: the first nix-shell builds
# GCC and the libraries from source, once per pin.
#
# With JOLT_WINDOWS=1 in the environment, the shell also has go++'s GCC 16
# for MinGW-w64 (UCRT) with its static libraries (third_party/go++/nix/
# windows.nix), whose drivers the configuration windows-amd64-gcc of
# jolt.workspace names (docs/windows-port.md):
#
#   JOLT_WINDOWS=1 artifacts/jolt/bin/jolt build jolt.cli@windows-amd64-gcc
#
# Without it the shell is as before: Linux's builds don't build the cross
# GCC, and their Nix environment (DIST-005) doesn't carry it.
let
  nixpkgs = builtins.fetchTarball {
    url = "https://github.com/NixOS/nixpkgs/archive/2786a2a72088ecf32aea5b3ec52099e6a7cff78f.tar.gz";
    sha256 = "0fm3lxj743j3ksdhs31lb2sn9bkix3kvam2qb4hc8ipr2yzmbxbz";
  };
  pkgs = import nixpkgs { };
  musl = pkgs.pkgsMusl;
  windows = builtins.getEnv "JOLT_WINDOWS" == "1";
  mingw = (import ./third_party/go++/nix/windows.nix).toolchain;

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
  rustcWrapped = pkgs.pkgsCross.musl64.buildPackages.rustc;
  # That rustc with the llvm-tools component, which coverage measures Rust
  # tests with (COVERAGE-001 rule 6): llvm-profdata and llvm-cov in
  # lib/rustlib/<host triple>/bin of its sysroot. Its sysroot is the wrapped
  # rustc's, linked entry by entry, with those two of the LLVM of rustc's
  # version (23) added; its rustc and rustdoc are the wrapper's scripts with
  # --sysroot naming it.
  rustc = let
    sysroot = rustcWrapped.unwrapped;
    host = "x86_64-unknown-linux-gnu";
  in pkgs.runCommand "x86_64-unknown-linux-musl-rustc-llvm-tools-${rustcWrapped.version}" { } ''
    mkdir -p $out/bin $out/lib/rustlib/${host}/bin
    for e in ${sysroot}/lib/rustlib/*; do
      [ "$(basename $e)" = ${host} ] || ln -s $e $out/lib/rustlib/
    done
    for e in ${sysroot}/lib/rustlib/${host}/*; do
      [ "$(basename $e)" = bin ] || ln -s $e $out/lib/rustlib/${host}/
    done
    ln -s ${sysroot}/lib/rustlib/${host}/bin/* $out/lib/rustlib/${host}/bin/
    ln -s ${llvm.llvm}/bin/llvm-profdata ${llvm.llvm}/bin/llvm-cov $out/lib/rustlib/${host}/bin/
    for p in rustc rustdoc; do
      sed 's|--sysroot ${sysroot}|--sysroot '"$out"'|' ${rustcWrapped}/bin/$p > $out/bin/$p
      chmod +x $out/bin/$p
    done
  '';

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

  # Node.js 22, whose node and npm the tests of the node toolchain and the
  # npm rules find on PATH (NODE-001 to NODE-003).
  nodejs = pkgs.nodejs_22;

  # Vitest 3.2.4 and the packages it requires on Linux x86-64, as the
  # registry serves their tarballs, fetched by the sha512 integrity of
  # tests/node/vitest/package-lock.json (the lock npm writes, without the
  # packages of other platforms), for the test of preset.npm.vitest
  # (NODE-003 S05), which serves them from its registry: the fixture's
  # package.json and lock, and tarballs/<path of the resolved URL>, once
  # for a version the lock has at several places.
  vitestLock = builtins.fromJSON (builtins.readFile ./tests/node/vitest/package-lock.json);
  vitestTarballs = pkgs.runCommand "jolt-test-node-vitest" { } (''
    mkdir -p $out/tarballs
    cp ${./tests/node/vitest/package.json} $out/package.json
    cp ${./tests/node/vitest/package-lock.json} $out/package-lock.json
  '' + builtins.concatStringsSep "" (pkgs.lib.mapAttrsToList (key: p:
    let rel = pkgs.lib.removePrefix "https://registry.npmjs.org/" p.resolved; in ''
      mkdir -p $out/tarballs/${builtins.dirOf rel}
      [ -e $out/tarballs/${rel} ] || cp ${pkgs.fetchurl { url = p.resolved; hash = p.integrity; }} $out/tarballs/${rel}
    '') (pkgs.lib.filterAttrs (key: p: key != "") vitestLock.packages)));

  # MkDocs 1.6.1 and the packages it requires on Linux, as the wheels PyPI
  # serves, fetched by their sha256, for the tests of rule.mkdocs
  # (DOCS-001), which serve them from their package index as those of
  # rule.pytest do. MarkupSafe and PyYAML are built for an interpreter's
  # version: their wheels for CPython 3.12, 3.13 and 3.14, of which the
  # test's packages file pins all and python.wheels takes the one the
  # interpreter supports.
  mkdocsWheels = pkgs.runCommand "jolt-test-mkdocs-wheels" { } (''
    mkdir -p $out
  '' + builtins.concatStringsSep "" (map (w: ''
    cp ${pkgs.fetchurl { name = w.file; url = w.url; sha256 = w.sha256; }} $out/${w.file}
  '') [
    { file = "click-8.1.8-py3-none-any.whl"; sha256 = "63c132bbbed01578a06712a2d1f497bb62d9c1c0d329b7903a866228027263b2";
      url = "https://files.pythonhosted.org/packages/7e/d4/7ebdbd03970677812aac39c869717059dbb71a4cfc033ca6e5221787892c/click-8.1.8-py3-none-any.whl"; }
    { file = "ghp_import-2.1.0-py3-none-any.whl"; sha256 = "8337dd7b50877f163d4c0289bc1f1c7f127550241988d568c1db512c4324a619";
      url = "https://files.pythonhosted.org/packages/f7/ec/67fbef5d497f86283db54c22eec6f6140243aae73265799baaaa19cd17fb/ghp_import-2.1.0-py3-none-any.whl"; }
    { file = "jinja2-3.1.6-py3-none-any.whl"; sha256 = "85ece4451f492d0c13c5dd7c13a64681a86afae63a5f347908daf103ce6d2f67";
      url = "https://files.pythonhosted.org/packages/62/a1/3d680cbfd5f4b8f15abc1d571870c5fc3e594bb582bc3b64ea099db13e56/jinja2-3.1.6-py3-none-any.whl"; }
    { file = "Markdown-3.7-py3-none-any.whl"; sha256 = "7eb6df5690b81a1d7942992c97fad2938e956e79df20cbc6186e9c3a77b1c803";
      url = "https://files.pythonhosted.org/packages/3f/08/83871f3c50fc983b88547c196d11cf8c3340e37c32d2e9d6152abe2c61f7/Markdown-3.7-py3-none-any.whl"; }
    { file = "markupsafe-3.0.3-cp312-cp312-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; sha256 = "d6dd0be5b5b189d31db7cda48b91d7e0a9795f31430b7f271219ab30f1d3ac9d";
      url = "https://files.pythonhosted.org/packages/3c/2e/8d0c2ab90a8c1d9a24f0399058ab8519a3279d1bd4289511d74e909f060e/markupsafe-3.0.3-cp312-cp312-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; }
    { file = "markupsafe-3.0.3-cp313-cp313-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; sha256 = "ccfcd093f13f0f0b7fdd0f198b90053bf7b2f02a3927a30e63f3ccc9df56b676";
      url = "https://files.pythonhosted.org/packages/a9/21/9b05698b46f218fc0e118e1f8168395c65c8a2c750ae2bab54fc4bd4e0e8/markupsafe-3.0.3-cp313-cp313-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; }
    { file = "markupsafe-3.0.3-cp314-cp314-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; sha256 = "457a69a9577064c05a97c41f4e65148652db078a3a509039e64d3467b9e7ef97";
      url = "https://files.pythonhosted.org/packages/41/3c/a36c2450754618e62008bf7435ccb0f88053e07592e6028a34776213d877/markupsafe-3.0.3-cp314-cp314-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; }
    { file = "mergedeep-1.3.4-py3-none-any.whl"; sha256 = "70775750742b25c0d8f36c55aed03d24c3384d17c951b3175d898bd778ef0307";
      url = "https://files.pythonhosted.org/packages/2c/19/04f9b178c2d8a15b076c8b5140708fa6ffc5601fb6f1e975537072df5b2a/mergedeep-1.3.4-py3-none-any.whl"; }
    { file = "mkdocs_get_deps-0.2.0-py3-none-any.whl"; sha256 = "2bf11d0b133e77a0dd036abeeb06dec8775e46efa526dc70667d8863eefc6134";
      url = "https://files.pythonhosted.org/packages/9f/d4/029f984e8d3f3b6b726bd33cafc473b75e9e44c0f7e80a5b29abc466bdea/mkdocs_get_deps-0.2.0-py3-none-any.whl"; }
    { file = "mkdocs-1.6.1-py3-none-any.whl"; sha256 = "db91759624d1647f3f34aa0c3f327dd2601beae39a366d6e064c03468d35c20e";
      url = "https://files.pythonhosted.org/packages/22/5b/dbc6a8cddc9cfa9c4971d59fb12bb8d42e161b7e7f8cc89e49137c5b279c/mkdocs-1.6.1-py3-none-any.whl"; }
    { file = "packaging-24.2-py3-none-any.whl"; sha256 = "09abb1bccd265c01f4a3aa3f7a7db064b36514d2cba19a2f694fe6150451a759";
      url = "https://files.pythonhosted.org/packages/88/ef/eb23f262cca3c0c4eb7ab1933c3b1f03d021f2c48f54763065b6f0e321be/packaging-24.2-py3-none-any.whl"; }
    { file = "pathspec-0.12.1-py3-none-any.whl"; sha256 = "a0d503e138a4c123b27490a4f7beda6a01c6f288df0e4a8b79c7eb0dc7b4cc08";
      url = "https://files.pythonhosted.org/packages/cc/20/ff623b09d963f88bfde16306a54e12ee5ea43e9b597108672ff3a408aad6/pathspec-0.12.1-py3-none-any.whl"; }
    { file = "platformdirs-4.3.6-py3-none-any.whl"; sha256 = "73e575e1408ab8103900836b97580d5307456908a03e92031bab39e4554cc3fb";
      url = "https://files.pythonhosted.org/packages/3c/a6/bc1012356d8ece4d66dd75c4b9fc6c1f6650ddd5991e421177d9f8f671be/platformdirs-4.3.6-py3-none-any.whl"; }
    { file = "python_dateutil-2.9.0.post0-py2.py3-none-any.whl"; sha256 = "a8b2bc7bffae282281c8140a97d3aa9c14da0b136dfe83f850eea9a5f7470427";
      url = "https://files.pythonhosted.org/packages/ec/57/56b9bcc3c9c6a792fcbaf139543cee77261f3651ca9da0c93f5c1221264b/python_dateutil-2.9.0.post0-py2.py3-none-any.whl"; }
    { file = "pyyaml_env_tag-0.1-py3-none-any.whl"; sha256 = "af31106dec8a4d68c60207c1886031cbf839b68aa7abccdb19868200532c2069";
      url = "https://files.pythonhosted.org/packages/5a/66/bbb1dd374f5c870f59c5bb1db0e18cbe7fa739415a24cbd95b2d1f5ae0c4/pyyaml_env_tag-0.1-py3-none-any.whl"; }
    { file = "pyyaml-6.0.3-cp312-cp312-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; sha256 = "ba1cc08a7ccde2d2ec775841541641e4548226580ab850948cbfda66a1befcdc";
      url = "https://files.pythonhosted.org/packages/8b/9d/b3589d3877982d4f2329302ef98a8026e7f4443c765c46cfecc8858c6b4b/pyyaml-6.0.3-cp312-cp312-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; }
    { file = "pyyaml-6.0.3-cp313-cp313-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; sha256 = "0f29edc409a6392443abf94b9cf89ce99889a1dd5376d94316ae5145dfedd5d6";
      url = "https://files.pythonhosted.org/packages/74/27/e5b8f34d02d9995b80abcef563ea1f8b56d20134d8f4e5e81733b1feceb2/pyyaml-6.0.3-cp313-cp313-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; }
    { file = "pyyaml-6.0.3-cp314-cp314-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; sha256 = "c458b6d084f9b935061bc36216e8a69a7e293a2f1e68bf956dcd9e6cbcd143f5";
      url = "https://files.pythonhosted.org/packages/88/f9/16491d7ed2a919954993e48aa941b200f38040928474c9e85ea9e64222c3/pyyaml-6.0.3-cp314-cp314-manylinux2014_x86_64.manylinux_2_17_x86_64.manylinux_2_28_x86_64.whl"; }
    { file = "six-1.17.0-py2.py3-none-any.whl"; sha256 = "4721f391ed90541fddacab5acf947aa0d3dc7d27b2e1e8eda2be8970586c3274";
      url = "https://files.pythonhosted.org/packages/b7/ce/149a00dd41f10bc29e5921b496af8b574d8413afcd5e30dfa0ed46c2cc5e/six-1.17.0-py2.py3-none-any.whl"; }
    { file = "watchdog-6.0.0-py3-none-manylinux2014_x86_64.whl"; sha256 = "20ffe5b202af80ab4266dcd3e91aae72bf2da48c0d33bdb15c66658e685e94e2";
      url = "https://files.pythonhosted.org/packages/b5/e8/dbf020b4d98251a9860752a094d09a65e1b436ad181faf929983f697048f/watchdog-6.0.0-py3-none-manylinux2014_x86_64.whl"; }
  ]));

  # The msvc CRT and the Windows SDK, for the tests of an msvc toolchain from
  # a task (DSL-016, CXX-004), which build for windows-amd64 on Linux with
  # LLVM's clang-cl, lld-link and llvm-lib (in tools below): what xwin
  # downloads from Microsoft for x64, without the debug runtime, splatted
  # without symbolic links and trimmed to what the tests use: the CRT's
  # headers, the UCRT's headers, and the import libraries of the DLL runtime
  # (/MD) and kernel32. Building the shell accepts Microsoft's license for
  # them (https://go.microsoft.com/fwlink/?LinkId=2086102): they are for
  # development use only and aren't redistributed. nix/vs17-channel.json is
  # the VS 17 release channel manifest of 2026-12-11 (VS 17.14.46); xwin 0.9.0
  # can't unpack SDK 10.0.26100's headers, hence 10.0.22621. A fixed-output
  # derivation: it may download, and its result is checked against
  # outputHash. To update: change the versions or the manifest, set
  # outputHash = pkgs.lib.fakeHash, build the shell and paste the hash it
  # prints.
  xwinSdkVersion = "10.0.22621";
  xwinCrtVersion = "14.44.17.14";
  xwin = pkgs.stdenvNoCC.mkDerivation {
    name = "jolt-test-xwin-msvc-${xwinCrtVersion}-sdk-${xwinSdkVersion}-x64";
    nativeBuildInputs = [ pkgs.xwin pkgs.cacert ];
    dontUnpack = true;
    buildPhase = ''
      export SSL_CERT_FILE=${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt
      xwin --accept-license --manifest ${./nix/vs17-channel.json} \
        --sdk-version ${xwinSdkVersion} --crt-version ${xwinCrtVersion} \
        --arch x86_64 --cache-dir "$TMPDIR/xwin" --http-retry 3 \
        splat --disable-symlinks --use-winsysroot-style --preserve-ms-arch-notation --output "$TMPDIR/splat"
      # xwin moves files, which fails across file systems: splat in
      # $TMPDIR, then copy what the tests use.
      s="$TMPDIR/splat"
      crt="VC/Tools/MSVC/${xwinCrtVersion}"
      sdk="Windows Kits/10"
      mkdir -p "$out/$crt/lib/x64" "$out/$sdk/Include/${xwinSdkVersion}" "$out/$sdk/Lib/${xwinSdkVersion}/ucrt/x64" "$out/$sdk/Lib/${xwinSdkVersion}/um/x64"
      cp -r "$s/$crt/include" "$out/$crt/include"
      for l in msvcrt vcruntime msvcprt oldnames; do cp "$s/$crt/lib/x64/$l.lib" "$out/$crt/lib/x64/"; done
      cp -r "$s/$sdk/Include/${xwinSdkVersion}/ucrt" "$out/$sdk/Include/${xwinSdkVersion}/ucrt"
      cp "$s/$sdk/Lib/${xwinSdkVersion}/ucrt/x64/ucrt.lib" "$out/$sdk/Lib/${xwinSdkVersion}/ucrt/x64/"
      cp "$s/$sdk/Lib/${xwinSdkVersion}/um/x64/kernel32.Lib" "$out/$sdk/Lib/${xwinSdkVersion}/um/x64/kernel32.lib"
    '';
    dontInstall = true;
    dontFixup = true;
    outputHashMode = "recursive";
    outputHashAlgo = "sha256";
    outputHash = "sha256-iTRtwzb/ua6NJqq6gXnC88QfoLBIwLk3yV4X4BJxUJ8=";
  };
  llvm = pkgs.llvmPackages_23;

  # The JUnit Platform console launcher, the standalone jar that holds the
  # JUnit Jupiter API and engine too, as Maven Central serves it, fetched by
  # its sha256, for the tests of rule.java.test (JAVA-004), which serve it
  # from their Maven repository.
  javaJars = pkgs.runCommand "jolt-test-java-jars" { } ''
    mkdir -p $out
    cp ${pkgs.fetchurl {
      name = "junit-platform-console-standalone-1.11.3.jar";
      url = "https://repo.maven.apache.org/maven2/org/junit/platform/junit-platform-console-standalone/1.11.3/junit-platform-console-standalone-1.11.3.jar";
      sha256 = "33440476714985bda2584ed6c70d0d877085012343be67e961dcf80dac596227";
    }} $out/junit-platform-console-standalone-1.11.3.jar
  '';

  # The OpenAPI v3 documents of the Kubernetes 1.33 API that Jolt's Helm
  # chart uses (core v1 and apps/v1), as the Kubernetes repository has them
  # in api/openapi-spec/v3 at v1.33.0, and cert-manager 1.17.2's
  # CustomResourceDefinitions, fetched by their sha256, for the tests of the
  # chart (DIST-010), which validate its manifests with rule.k8s.validate.
  k8sSchemas = pkgs.runCommand "jolt-test-k8s-1.33-schemas" { } (''
    mkdir -p $out
  '' + builtins.concatStringsSep "" (map (f: ''
    cp ${pkgs.fetchurl { name = f.file; url = "https://raw.githubusercontent.com/kubernetes/kubernetes/v1.33.0/api/openapi-spec/v3/${f.file}"; sha256 = f.sha256; }} $out/${f.file}
  '') [
    { file = "api__v1_openapi.json"; sha256 = "752ac7998862d2b1dc2d1faf6cbcee39b386797765af6411910bdde3efb85c03"; }
    { file = "apis__apps__v1_openapi.json"; sha256 = "377bb660a128135148f44c3298867460f8fb4d1d52a41497b469fbee16bd69e4"; }
  ]));
  certManagerCrds = pkgs.fetchurl {
    name = "cert-manager-1.17.2.crds.yaml";
    url = "https://github.com/cert-manager/cert-manager/releases/download/v1.17.2/cert-manager.crds.yaml";
    sha256 = "b95e5411e6df870766dcc6b2f75a5198fc054be6143392fa283cdf8b404c7f35";
  };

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
    # LLVM's msvc-compatible driver, linker, librarian and resource compiler
    # (CXX-017), by those names alone: clang and clang++ on PATH would be
    # the builtin clang toolchain (DSL-023). The unwrapped clang: Nix's cc
    # wrapper adds flags for Linux.
    ln -s ${llvm.clang-unwrapped}/bin/clang-cl ${llvm.lld}/bin/lld-link ${llvm.llvm}/bin/llvm-lib ${llvm.llvm}/bin/llvm-rc $out/bin/
    # LLVM's clang-tidy, of the same clang, which the tests of rule.cxx.tidy
    # find on PATH for the gcc toolchain (CXX-010 rule 9).
    ln -s ${llvm.clang-unwrapped}/bin/clang-tidy $out/bin/
    # doxygen, and graphviz's dot for its graphs, which the tests of
    # rule.doxygen run (DOCS-002).
    ln -s ${pkgs.doxygen}/bin/doxygen ${pkgs.graphviz}/bin/dot $out/bin/
    # helm and kustomize, which the tests of rule.helm.template and
    # rule.kustomize.build run (K8S-002, K8S-003).
    ln -s ${pkgs.kubernetes-helm}/bin/helm ${pkgs.kustomize}/bin/kustomize $out/bin/
    # The .NET 8 SDK, the binary cache's build of Microsoft's, which the
    # tests of the dotnet toolchain, jolt generate nuget.lock and the .NET rules
    # build with (DOTNET-001 to DOTNET-003): its dotnet, whose links lead to
    # the dotnet root, which holds the SDK, the targeting pack and the
    # shared runtime of net8.0. The tests make their NuGet packages
    # themselves and serve them from their own feed.
    ln -s ${pkgs.dotnetCorePackages.sdk_8_0-bin}/bin/dotnet $out/bin/
    # OpenSSH's ssh, sshd and ssh-keygen: the tests of rule.git over ssh
    # (DOWNLOAD-003 S03, S04) serve repositories with a non-root sshd and
    # fetch with ssh, with keys ssh-keygen makes.
    ln -s ${pkgs.openssh}/bin/ssh ${pkgs.openssh}/bin/sshd ${pkgs.openssh}/bin/ssh-keygen $out/bin/
    # A JDK 21's javac, java and jar, which the tests of the java toolchain
    # and the Java rules find on PATH (JAVA-001 to JAVA-004).
    ln -s ${pkgs.jdk21_headless}/bin/javac ${pkgs.jdk21_headless}/bin/java ${pkgs.jdk21_headless}/bin/jar $out/bin/
    # Node.js 22's node and npm, which the tests of the node toolchain and
    # the npm rules find on PATH (NODE-001 to NODE-003).
    ln -s ${nodejs}/bin/node ${nodejs}/bin/npm $out/bin/
    # The linters and formatters of rule.lint's presets, which its tests run
    # (LINT-001): LLVM's clang-format, of the same clang as clang-tidy,
    # ShellCheck, Ruff and rustfmt; gofmt is go's, above.
    ln -s ${llvm.clang-unwrapped}/bin/clang-format ${pkgs.shellcheck}/bin/shellcheck ${pkgs.ruff}/bin/ruff ${pkgs.rustfmt}/bin/rustfmt $out/bin/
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
  ] ++ pkgs.lib.optional windows mingw;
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
    # The wheels of MkDocs and what it requires, which the tests of
    # rule.mkdocs serve from their package index (DOCS-001).
    export JOLT_TEST_PYTHON_MKDOCS=${mkdocsWheels}
    # The msvc CRT and the Windows SDK that xwin downloads, for the tests of
    # an msvc toolchain from a task (DSL-016, CXX-004).
    export JOLT_TEST_XWIN=${xwin}
    # The JUnit Platform console launcher's jar, which the tests of
    # rule.java.test serve from their Maven repository (JAVA-004).
    export JOLT_TEST_JAVA_JUNIT=${javaJars}
    # Vitest's tarballs, which the test of preset.npm.vitest serves from its
    # npm registry (NODE-003 S05).
    export JOLT_TEST_NODE_VITEST=${vitestTarballs}
    # The bundle of trusted root certificates of Jolt's container image
    # (DIST-009): nixpkgs' cacert, Mozilla's CA list as NSS ships it, pinned
    # with nixpkgs; the task jolt.ca_bundle of jolt.build copies it.
    export JOLT_CA_BUNDLE=${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt
    # The Kubernetes 1.33 API schemas and cert-manager's
    # CustomResourceDefinitions, which the tests of Jolt's Helm chart
    # validate its manifests against (DIST-010).
    export JOLT_TEST_K8S_SCHEMAS=${k8sSchemas}
    export JOLT_TEST_CERT_MANAGER_CRDS=${certManagerCrds}
  '';
}
