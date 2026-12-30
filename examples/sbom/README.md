# sbom: a bill of materials from the build

A software bill of materials (SBOM) lists every component of a program,
with its version, origin and license. Jolt knows these from the build, so
no scanner runs and nothing is guessed: what the document lists is what
the program was built from.

- `zlib_src` (`third_party/`) downloads zlib with `rule.http.get`, and
  declares its license and license file with `rule.sbom.license`
  (SBOM-001). The file is pinned by its SHA-256: an update of zlib that
  changes the text of its license fails the build until someone has read
  it and changed the pin.
- `zlib` compiles a library from that download, and `json_src` checks out
  nlohmann/json with `rule.git`. Each declares its license.
- `app` (`app/`) is a program that uses both, under a license of its own.
- `app.sbom` requires `app` and uses `rule.sbom`, which writes a CycloneDX
  1.6 document of `app` and everything it is built from.
- `app.spdx` writes the same in SPDX 2.3 (`format = spdx`).

```sh
cd examples/sbom
jolt build app.sbom          # the bill of materials alone
jolt                         # the program and both documents
```

The bill of materials compiles nothing. It needs the downloads, for their
license files, and not the program:

```text
$ jolt build app.sbom
succeeded index . (0.0 s)
succeeded toolchain.discover linux-amd64-gcc (0.6 s)
succeeded app@linux-amd64-gcc sbom.license license.json (0.0 s)
succeeded zlib@linux-amd64-gcc sbom.license license.json (0.0 s)
succeeded zlib_src@linux-amd64-gcc http zlib-1.3.1.tar.gz (0.6 s)
succeeded zlib_src@linux-amd64-gcc sbom.license license.json (0.0 s)
succeeded json_src@linux-amd64-gcc git json (2.8 s)
succeeded json_src@linux-amd64-gcc sbom.license license.json (0.0 s)
succeeded app.sbom@linux-amd64-gcc sbom app.sbom.cdx.json (0.0 s)
build succeeded in 3.5 s
```

It leaves the document, and a copy of each license file under its hash, in
`.jolt/out/linux-amd64-gcc/app.sbom/sbom/`:

```text
app.sbom.cdx.json
licenses/sha256/845efc77857d485d91fb3e0b884aaa929368c717ae8186b66fe1ed2495753243
licenses/sha256/86b998c792894ccb911a1cb7994f7a9652894e7a094c0b5e45be2f553f45cf14
```

With `jq`, the components, their licenses and whether they are part of the
program:

```text
$ jq -r '.components[] | [.scope, .name, (.licenses[0] | .expression // .license.name)] | @tsv' \
    .jolt/out/linux-amd64-gcc/app.sbom/sbom/app.sbom.cdx.json | column -t
required  json               MIT
required  zlib-1.3.1.tar.gz  Zlib
required  app                Apache-2.0
required  json_src           MIT
required  zlib               Zlib
required  zlib_src           Zlib
excluded  gcc                NOASSERTION
```

`json` and `zlib-1.3.1.tar.gz` are what was fetched, with the URL and the
commit or hash in their `purl`; `json_src`, `zlib_src`, `zlib` and `app` are
the tasks. `excluded` marks what only took part in the build, here the
compiler. Jolt reads no license out of a file's text: a component whose
task and package declare none gets `NOASSERTION`, as gcc does, which makes
them easy to find.

The document has no timestamp, user or machine path, so it is the same
wherever it is written, and is cached like any other result. A task's
version is a hash of its jobs' influences: after an edit of `app/main.cpp`,
`jolt build app.sbom` gives a document that differs in `app`'s version and
in the serial number, which is made from the content. With another version
of gcc on the machine, gcc's version differs too, and those of the tasks it
compiles, `app` and `zlib`.

To see the pin at work, change a digit of the hash in
`third_party/jolt.build`, and build again. The build fails, names the file
and both hashes, and writes no document.

It needs outbound HTTPS to github.com, and `git` on `PATH` for the checkout.
