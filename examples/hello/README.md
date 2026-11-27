# hello: a C++ library and an executable

`greet` is a static library (`rule.cxx.library`) whose headers export makes
`greet/include` visible to the tasks that require it. `hello` is an
executable (`rule.cxx.executable`) that requires `greet`.

```sh
cd examples/hello
jolt build                                   # builds default, which requires hello
.jolt/out/linux-amd64-gcc/hello/bin/hello Jolt   # Hello, Jolt!
```

A second `jolt build` finds every job in the cache and runs nothing.
Changing `greet/src/greet.cpp` rebuilds only its compile, the archive and
the link.
