# A shell with what the new Jolt needs to build Jolt (jolt.workspace): GCC 16,
# which C++26 with static reflection needs (ADR-0001), the system libraries
# of rules/system.rules (DSL-018), cmake, ninja, make and meson, which the
# tests of rule.cmake and rule.meson run (CMAKE-001, MESON-001), and
# protoc, which generates C++ from the
# contracts' .proto files (rules/jolt.rules, ADR-0010).
#
#   nix-shell
#   artifacts/jolt/bin/jolt build
#
# nixpkgs is pinned to a nixos-unstable commit that has GCC 16.2.0.
let
  nixpkgs = builtins.fetchTarball {
    url = "https://github.com/NixOS/nixpkgs/archive/2786a2a72088ecf32aea5b3ec52099e6a7cff78f.tar.gz";
    sha256 = "0fm3lxj743j3ksdhs31lb2sn9bkix3kvam2qb4hc8ipr2yzmbxbz";
  };
  pkgs = import nixpkgs { };
in
(pkgs.mkShell.override { stdenv = pkgs.gcc16Stdenv; }) {
  packages = [
    pkgs.liburing
    pkgs.openssl
    pkgs.zlib
    pkgs.gtest
    pkgs.cmake
    pkgs.ninja
    pkgs.meson
    pkgs.gnumake
    pkgs.protobuf
  ];
}
