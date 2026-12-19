# Java programs and JUnit tests

A configuration can name a java toolchain: one JDK, and a set of Maven
artifacts locked by their hashes. `rule.java.library`,
`rule.java.executable` and `rule.java.test` compile with that JDK's
`javac`, against those artifacts' jars, and run tests on the JUnit
Platform. The jars are fetched by Jolt itself and checked against their
hashes; no job gets network access, and no Maven or Gradle runs.

## A java toolchain in the configuration

The builtin toolchain `java` is the `javac` on `PATH` (in a workspace with
a [Nix shell](configurations.md), the shell's `PATH`), with its symbolic
links followed; its JDK's home is the directory above its `bin`, which has
`java` and `jar` too. Define one with a version, Maven artifacts and a
lock file in a `*.rules` file of the rules directory, and name it in the
configuration's toolchain list next to its C/C++ one:

```jolt
# rules/toolchains.rules
toolchain jdk21 : java {
  version   = "21"
  artifacts = ["com.google.guava:guava:33.3.1-jre",
               "org.junit.platform:junit-platform-console-standalone:1.11.3",
               "org.junit.jupiter:junit-jupiter-api"]
  boms      = ["org.junit:junit-bom:5.11.3"]
  lock      = "maven.lock"
}
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "jdk21"]
}
```

| Setting | Meaning |
| --- | --- |
| `version` | Matches `javac -version`'s version as for any toolchain: `"21"` matches 21.0.5. A JDK of another version fails the build before it starts. |
| `artifacts` | Maven artifacts, `<groupId>:<artifactId>[:<version>[:<classifier>]]`. Without a version, one of `boms` manages it. |
| `boms` | BOMs, `<groupId>:<artifactId>:<version>`, whose `dependencyManagement` gives versions. |
| `exclusions` | `<groupId>:<artifactId>`s left out of the whole dependency graph. |
| `repository` | The Maven repository, an `https://` URL; Maven Central (`https://repo.maven.apache.org/maven2`) by default. |
| `lock` | The lock file, relative to the `*.rules` file. Write it with `jolt generate maven.lock`. |

The JDK's identity, which the fingerprint of every job that compiles or
runs Java covers, is its version and the content of its home directory
(for a JDK in the Nix store, the names of its store paths); `JAVA_HOME`,
`CLASSPATH` and the JVM's option variables of the machine aren't passed to
jobs. A task can also be the toolchain: `export toolchain { kind = "java",
home = ... }` of a task that unpacks a JDK.

## The lock file

```sh
jolt generate maven.lock jdk21
```

resolves the toolchain's artifacts from the repository's POMs, as Maven
does: parents, properties, `dependencyManagement`, imported BOMs, profiles
active by default, the compile and runtime scopes, exclusions and
relocations, with version ranges from `maven-metadata.xml`. Where versions
of one artifact conflict, the highest wins; a version written in
`artifacts`, then one a BOM manages, wins over both. It writes every
artifact of the closure with its version, the sha256 of its jar and its
dependencies, and prints what it added, removed or changed:

```text
jdk21:
  added com.google.guava:guava 33.3.1-jre
  added com.google.guava:failureaccess 1.0.2
  ...
wrote rules/maven.lock: 9 artifacts
```

Run again with the same inputs, it writes the same bytes and prints
`rules/maven.lock is unchanged`. A `-SNAPSHOT` version, an artifact whose
type isn't `jar` and a file the repository doesn't have are errors that
name the toolchain, the artifact and the chain of artifacts that requires
it; the lock file is then left as it was.

The build checks the lock against the definition before it starts: a lock
whose artifacts, BOMs or exclusions are not those of the definition says
to run `jolt generate maven.lock <toolchain>` again.

## Fetching the jars

A job `java.artifacts` of the toolchain, which Jolt performs, fetches each
locked jar from the repository and checks its sha256; its fingerprint
covers the lock file alone, so the jars are fetched once and kept in the
cache. Your `client.conf` can name another repository, a mirror, for
every java toolchain without changing any fingerprint:

```text
maven {
  repository = "https://maven.example.com/maven2"
}
```

A private repository's credential is an entry for its host in the
`credentials` block of `client.conf` (or a worker's `worker.conf`), as for
every download Jolt performs ([private servers](downloads.md#private-servers));
the fetch of the jars and `jolt generate maven.lock` both send it.

## Libraries and programs

```jolt
task text {
  use rule.java.library {
    sources = glob("src/**/*.java")
    maven   = ["com.google.guava:guava"]
  }
}

task greeter {
  requires = [text]
  use rule.java.executable {
    sources    = ["src/Main.java"]
    main_class = "example.greeter.Main"
  }
}
```

| Param | Rules | Meaning |
| --- | --- | --- |
| `sources` | all | The `.java` files. |
| `resources`, `resource_root` | all | Files put in the jar, at their path below `resource_root`. |
| `maven` | all | The Maven artifacts the code uses, `<groupId>:<artifactId>`, each in the lock; their dependencies come with them. |
| `processors` | all | Maven artifacts that are annotation processors. Without any, javac runs with `-proc:none`. |
| `release` | all | `javac --release`. |
| `javacopts` | all | More javac options. `-encoding UTF-8` unless they set one. |
| `name` | all | The jar's name, the task's by default. |
| `main_class` | `java.executable` | The class with `main`, written into the jar's manifest. |
| `jvm_flags` | `java.executable`, `java.test` | Options of the JVM, written into the launcher. |

Each task's code is compiled into one jar, reproducibly: the same inputs
give the same bytes. A library exports the artifact `java`, its jars and
its Maven artifacts with their versions from the lock
(`com.google.guava:guava:33.3.1-jre`), which tasks that require it compile
and run against. `rule.java.executable`'s `bin` artifact holds a launcher
script `<name>` (`<name>.cmd` on Windows), and its `lib` artifact, in
`<name>/`, the jars of the program, of the libraries it requires and of
their Maven artifacts; placed in `.jolt/out`, the launcher is
`.jolt/out/<config>/<task>/bin/<name>` and the jars are in
`.jolt/out/<config>/<task>/lib/<name>/`, which the launcher finds as
`../lib/<name>/` relative to itself, also when the contents of `bin` and
`lib` are copied to two sibling directories such as `/usr/bin` and
`/usr/lib` (DSL-037). The launcher runs `$JAVA_HOME/bin/java`, or `java`
on `PATH`. Another task's rule can run it as a tool (`tool greeter = task
greeter`): its jobs then get the JDK and both artifacts.

## Tests

```jolt
task text.test {
  requires = [text]
  param parallel: bool = false
  param filter: string = ""
  param tags: string = ""
  use rule.java.test {
    sources  = glob("test/**/*.java")
    parallel = parallel
    filter   = filter
    tags     = tags
  }
}
```

The tests are compiled with the JUnit console launcher's jar on the class
path, so they can use the JUnit Jupiter and JUnit 4 APIs it holds; the
lock must have `org.junit.platform:junit-platform-console-standalone`, 1.10
or later. The launcher runs them in a job without network:

- With `parallel = false`, one job `java.test` runs them all.
- With `parallel = true`, a job `java.list` lists the test classes and
  creates one `java.test` job per class, named by the class, which run side
  by side and on workers. When one class fails, building again runs only
  that class.

`filter` is a regular expression of class names (`--include-classname`),
`tags` a JUnit tag expression (`--include-tag`):

```sh
jolt build "text.test:filter='.*WordsTest',tags=fast"
jolt build text.test:parallel=true
```

A job `java.report` merges the reports into `<task>.xml`, the task's
`report` artifact, and the session artifact `junit`. A failed test fails
the build naming the task, the class and the test as `<class>.<method>`.
`java.test` jobs have `keep_going = true` and `java.report`
`after_failure = true`: the other classes still run when one fails.

Example: `examples/java` in the Jolt repository has a library that uses
Guava, a program and JUnit Jupiter tests, one of them tagged.
