# java: a Java library, a program and JUnit tests

The configuration names two toolchains, `["gcc", "jdk21"]` (DSL-005):
`jdk21` (`rules/toolchains.rules`) is the `javac` on `PATH`, of version
21, with two Maven artifacts, Guava and the JUnit console launcher
`junit-platform-console-standalone`, whose closure `rules/maven.lock`
pins by their sha256 (JAVA-001). `jolt generate maven.lock` wrote that file from
Maven Central's POMs (JAVA-002). Each build's `java.artifacts` job fetches
the locked jars from Maven Central (`https://repo.maven.apache.org/maven2`)
and checks their hashes, once: its result is cached.

- `text` compiles `Words.java`, which uses Guava's `Splitter` and
  `Joiner`, into `text.jar` with `rule.java.library` (JAVA-003). Its
  `maven` param names Guava; Guava's own dependencies come with it, from
  the lock.
- `greeter` requires `text` and builds a program with
  `rule.java.executable` (JAVA-003): `greeter.jar` with `Main-Class` in
  its manifest, and the launcher `bin/greeter`, which runs the jars of
  `lib/greeter/`: `text.jar`, Guava's and its dependencies'.
- `text.test` runs JUnit Jupiter tests of the library with
  `rule.java.test` (JAVA-004), in one `java.test` job, or with
  `parallel=true` in one job per test class, and merges the reports into
  `text.test.xml`. `WordsTest.greetsNobody` is tagged `fast`. Its params
  `parallel`, `filter` (a regular expression of class names) and `tags` (a
  JUnit tag expression) are bound in the request.

```sh
cd examples/java
jolt build                                          # greeter and text.test
.jolt/out/linux-amd64/greeter/bin/greeter Ada Bob Eve
jolt build text.test:parallel=true                  # one job per test class
jolt build "text.test:filter='.*WordsTest',tags=fast"
jolt generate maven.lock jdk21                               # after changing a version in rules/toolchains.rules
```

```text
$ jolt build
succeeded toolchain.discover linux-amd64 java (1.1 s)
succeeded jdk21@linux-amd64 java.artifacts (0.6 s)
succeeded text@linux-amd64 java.compile text.jar (2.6 s)
succeeded greeter@linux-amd64 java.compile greeter.jar (1.7 s)
succeeded text.test@linux-amd64 java.compile text.test.jar (2.4 s)
succeeded greeter@linux-amd64 java.bin greeter (0.0 s)
succeeded text.test@linux-amd64 java.test java/all.report (1.6 s)
╷
├─ JUnit Platform Suite ✔
├─ JUnit Jupiter ✔
│  ├─ WordsTest ✔
│  │  ├─ greetsNobody() ✔
│  │  ├─ greetsThree() ✔
│  │  └─ greetsOne() ✔
│  └─ NamesTest ✔
│     └─ trimsAndSkipsEmptyNames() ✔
└─ JUnit Vintage ✔
...
[         4 tests successful      ]
[         0 tests failed          ]

succeeded text.test@linux-amd64 java.report text.test.xml (0.0 s)
$ .jolt/out/linux-amd64/greeter/bin/greeter Ada Bob Eve
Hello, Ada, Bob and Eve!
$ jolt build text.test:parallel=true
succeeded text.test:parallel=true@linux-amd64 java.compile text.test.jar (1.2 s)
succeeded text.test:parallel=true@linux-amd64 java.list java.list (1.1 s)
...
succeeded text.test:parallel=true@linux-amd64 java.test example.text.NamesTest (1.3 s)
...
succeeded text.test:parallel=true@linux-amd64 java.test example.text.WordsTest (1.4 s)
...
succeeded text.test:parallel=true@linux-amd64 java.report text.test.xml (0.0 s)
$ jolt build "text.test:filter='.*WordsTest',tags=fast"
...
succeeded text.test:filter=.*WordsTest,tags=fast@linux-amd64 java.test java/all.report (1.6 s)
╷
├─ JUnit Platform Suite ✔
├─ JUnit Jupiter ✔
│  └─ WordsTest ✔
│     └─ greetsNobody() ✔
└─ JUnit Vintage ✔
...
```

The report of the last request,
`.jolt/out/linux-amd64/text.test+filter=.%2AWordsTest+tags=fast/report/text.test.xml`,
has one suite per test class and one case per test method:

```xml
<testsuites tests="1" failures="0" disabled="0" errors="0" time="0.043" name="AllTests">
  <testsuite name="example.text.WordsTest" tests="1" failures="0" disabled="0" skipped="0" errors="0" time="0.043">
    <testcase name="greetsNobody" status="run" result="completed" time="0.043" classname="example.text.WordsTest" />
  </testsuite>
</testsuites>
```

`jolt generate maven.lock` prints what it changed in the lock; run again with the
same inputs, it leaves the file as it is:

```text
$ jolt generate maven.lock jdk21
jdk21:
  added com.google.code.findbugs:jsr305 3.0.2
  added com.google.errorprone:error_prone_annotations 2.28.0
  added com.google.guava:failureaccess 1.0.2
  added com.google.guava:guava 33.3.1-jre
  added com.google.guava:listenablefuture 9999.0-empty-to-avoid-conflict-with-guava
  added com.google.j2objc:j2objc-annotations 3.0.0
  added org.checkerframework:checker-qual 3.43.0
  added org.junit.platform:junit-platform-console-standalone 1.11.3
wrote rules/maven.lock: 8 artifacts
$ jolt generate maven.lock jdk21
jdk21:
rules/maven.lock is unchanged
```

After a version change in `rules/toolchains.rules`, such as Guava
`33.3.1-jre` to another, `jolt build` fails before it starts and says to
run `jolt generate maven.lock jdk21` again; that prints a `changed` line for each
artifact whose version moved.

It needs `javac`, `java` and `jar` of a JDK 21 on `PATH` (the
repository's `shell.nix` provides them) and access to
`https://repo.maven.apache.org` for the `java.artifacts` job and for
`jolt generate maven.lock`.
