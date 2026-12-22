# Java programs and JUnit tests

Jolt compiles Java with the builtin rules `rule.java.library` and
`rule.java.executable`, and runs tests on the JUnit Platform with
`rule.java.test`. Read this page when your workspace holds Java sources
that you want compiled, packaged into jars and tested as part of the Jolt
build.

The rules don't run Maven or Gradle, and read no `pom.xml` or
`build.gradle`. Instead:

- A configuration names a **java toolchain**: one JDK, and a set of Maven
  artifacts (the libraries your code uses) locked by their hashes.
- The rules compile with that JDK's `javac`, against those artifacts'
  jars.
- Jolt fetches the jars itself and checks them against their hashes. No
  job gets network access.

The page uses these terms, which the tutorial introduces:

- A **task** is a named unit of work in a `jolt.build` file (a recipe). It
  applies a **rule**, reusable build logic such as `rule.java.library`,
  with a `use` line, and lists the tasks it depends on in `requires`. See
  [Tasks, parameters and dependencies](../language/tasks.md) and
  [How values reach rules](../language/data-flow.md).
- A rule gives the task **jobs**: the units that Jolt schedules, runs and
  caches. Each job runs in a **sandbox**, where it can read only its
  declared inputs, its dependencies' results and its toolchain, and has
  no network ([The sandbox](../rules/sandbox.md)).
- A job's **fingerprint** is a hash of everything that influences its
  result. A job whose fingerprint is already in the cache isn't run: its
  cached result, its **artifact**, is used instead
  ([Caching and fingerprints](../caching.md)). "Artifact" has two meanings
  on this page: a Jolt artifact is a job's cached output, and a Maven
  artifact is a library in a Maven repository. The text says "Maven
  artifact" for the second.
- A **configuration** is a named set of attributes in `jolt.workspace`
  that says what to build for: the OS, the architecture and the
  **toolchains** its jobs run
  ([Configurations and toolchains](configurations.md)).

The work has three steps, which the sections below follow: define the
toolchain, write its lock file with `jolt generate maven.lock`, and write
the tasks.

## A java toolchain in the configuration

The builtin toolchain `java` is the JDK installed on the machine:

- It is the JDK of the `javac` on `PATH`, with its symbolic links
  followed. In a workspace with a [Nix shell](configurations.md), it is
  the `javac` on the shell's `PATH`.
- The JDK's home is the directory above the `bin` that holds `javac`. That
  `bin` has `java` and `jar` too.

The builtin `java` has no Maven artifacts. To use any, and JUnit is one,
define a toolchain based on it, with a version, the Maven artifacts and a
lock file. The definition goes in a `*.rules` file of the workspace's
rules directory, the directory that `jolt.workspace` names with `rules`.
Then name the toolchain in the configuration's `toolchain` list, next to
its C/C++ one:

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

The definition reads:

- `jdk21` is the builtin `java`, and its JDK must be of version 21.
- `artifacts` lists the Maven artifacts the workspace's code uses
  directly: Guava, the JUnit console launcher that runs the tests, and the
  JUnit Jupiter API. The first two have a version. The third has none, so
  a BOM must give it.
- `boms` lists BOMs, Maven's "bills of materials": files that give the
  versions of a family of artifacts. Here JUnit's BOM gives the version of
  `junit-jupiter-api`.
- `lock` names the lock file, `rules/maven.lock`, which the next section
  writes.

The settings of a java toolchain:

| Setting | Meaning |
| --- | --- |
| `version` | Matches `javac -version`'s version as for any toolchain: `"21"` matches 21.0.5. A JDK of another version fails the build before it starts. |
| `artifacts` | Maven artifacts, `<groupId>:<artifactId>[:<version>[:<classifier>]]`. Without a version, one of `boms` manages it. |
| `boms` | BOMs, `<groupId>:<artifactId>:<version>`, whose `dependencyManagement` gives versions. |
| `exclusions` | `<groupId>:<artifactId>`s left out of the whole dependency graph. |
| `repository` | The Maven repository, an `https://` URL; Maven Central (`https://repo.maven.apache.org/maven2`) by default. |
| `lock` | The lock file, relative to the `*.rules` file. Write it with `jolt generate maven.lock`. |

The JDK has an **identity**, which the fingerprint of every job that
compiles or runs Java covers, so that those jobs run again when the JDK
changes. The identity is the JDK's version and the content of its home
directory. For a JDK in the Nix store, it is the names of its store paths
instead.

The machine's `JAVA_HOME`, `CLASSPATH` and the JVM's option variables
aren't passed to jobs, so they can't change a build's result.

A task can also provide the JDK, in place of one installed on the machine:
a task that unpacks a JDK exports it with
`export toolchain { kind = "java", home = ... }`.
[A toolchain from a task](configurations.md#a-toolchain-from-a-task)
describes how a toolchain definition names such a task.

## The lock file

The toolchain's definition lists only the Maven artifacts you use
directly. Each of them depends on others, and a build must use the same
versions of all of them every time. The **lock file** records that: every
jar of the resolved dependency graph, with its version and its sha256.
You don't write it by hand. This command writes it, and you check the
file in with the workspace:

```sh
jolt generate maven.lock jdk21
```

The command resolves the toolchain's artifacts from the repository's POMs,
as Maven does. It follows parents, properties, `dependencyManagement`,
imported BOMs, profiles active by default, the compile and runtime
scopes, exclusions and relocations, and takes version ranges from
`maven-metadata.xml`.

Where the graph asks for several versions of one artifact, the command
chooses one:

1. a version written in `artifacts`, if there is one;
2. otherwise the version a BOM manages, if one does;
3. otherwise the highest of the versions asked for.

It writes every artifact of the closure with its version, the sha256 of
its jar and its dependencies, and prints what it added, removed or
changed:

```text
jdk21:
  added com.google.guava:guava 33.3.1-jre
  added com.google.guava:failureaccess 1.0.2
  ...
wrote rules/maven.lock: 9 artifacts
```

Run again with the same inputs, it writes the same bytes and prints
`rules/maven.lock is unchanged`.

These are errors that name the toolchain, the artifact and the chain of
artifacts that requires it. The lock file is then left as it was:

- a `-SNAPSHOT` version;
- an artifact whose type isn't `jar`;
- a file the repository doesn't have.

Run the command again whenever you change the definition's artifacts,
BOMs or exclusions. The build checks the lock against the definition
before it starts: when the lock was written for other artifacts, BOMs or
exclusions than the definition has now, the build stops with an error
that says to run `jolt generate maven.lock <toolchain>` again.

## Fetching the jars

The lock file names the jars, and a job fetches them. The job
`java.artifacts` belongs to the toolchain, not to a task: Jolt adds one
for each configuration whose java toolchain sets artifacts, and performs
it itself. It fetches each
locked jar from the repository and checks its sha256.

Its fingerprint covers the lock file alone. The jars are therefore
fetched once and kept in the cache, until the lock file changes.

Your `client.conf`, your own settings file for Jolt
(`~/.config/jolt/client.conf`), can name another repository, a mirror,
for every java toolchain. This changes no fingerprint, because every jar
is checked against the lock's hash wherever it comes from:

```text
maven {
  repository = "https://maven.example.com/maven2"
}
```

A private repository needs a credential. It is an entry for the
repository's host in the `credentials` block of `client.conf` (or of a
worker's `worker.conf`), as for every download Jolt performs; see
[private servers](downloads.md#private-servers). Both the fetch of the
jars and `jolt generate maven.lock` send it.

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

The task `text` is a library. It compiles every `.java` file below `src/`
(`glob` lists the files that match the pattern) and names the one Maven
artifact its code imports, Guava. The name has no version: the version
comes from the lock.

The task `greeter` is a program. `requires = [text]` makes `text` its
dependency, so `Main.java` compiles and runs against `text`'s jar and
against Guava. `main_class` names the class whose `main` method starts
the program.

The params are set in the rule's use block, as above:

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

### What a library publishes

Each task's code is compiled into one jar, reproducibly: the same inputs
give the same bytes.

A library exports the artifact `java`. It holds the library's jars and
its Maven artifacts with their versions from the lock
(`com.google.guava:guava:33.3.1-jre`). Tasks that require the library
compile and run against both, which is why `greeter` above doesn't name
Guava itself.

### What a program publishes

`rule.java.executable` publishes two artifacts:

- `bin` holds a launcher script, `<name>` (`<name>.cmd` on Windows).
- `lib` holds, in a directory `<name>/`, the jars of the program, of the
  libraries it requires and of their Maven artifacts.

Jolt places them in the workspace's output directory: the launcher is
`.jolt/out/<config>/<task>/bin/<name>`, and the jars are in
`.jolt/out/<config>/<task>/lib/<name>/`. The launcher finds the jars as
`../lib/<name>/` relative to itself. It therefore also works when you
copy the contents of `bin` and `lib` to two sibling directories such as
`/usr/bin` and `/usr/lib`.

The launcher runs `$JAVA_HOME/bin/java`, or `java` on `PATH` when
`JAVA_HOME` isn't set. In the example in the Jolt repository:

```console
$ .jolt/out/linux-amd64/greeter/bin/greeter Ada Bob Eve
Hello, Ada, Bob and Eve!
```

Another task's rule can run the program as a tool
(`tool greeter = task greeter`,
[Tools and host programs](../rules/tools-and-hosts.md)). Its jobs then
get the JDK and both artifacts.

## Tests

`rule.java.test` compiles test classes and runs them with JUnit's console
launcher, as jobs, so that a passing test run is cached like a build.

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

The task requires the library under test, `text`, and compiles the test
sources below `test/`. It declares three params of its own, `parallel`,
`filter` and `tags`, and passes them to the rule's params of the same
names. A task's params can be bound on the command line, so this lets you
choose per build how the tests run.

The tests are compiled with the JUnit console launcher's jar on the class
path, so they can use the JUnit Jupiter and JUnit 4 APIs it holds. The
toolchain's lock must therefore have
`org.junit.platform:junit-platform-console-standalone`, 1.10 or later:
list it in the toolchain's `artifacts`, as the definition above does.

The launcher runs the tests in a job without network:

- With `parallel = false`, one job `java.test` runs them all.
- With `parallel = true`, a job `java.list` lists the test classes and
  creates one `java.test` job per class, named by the class. These jobs
  run side by side, and on the workers of a build cluster. When one class
  fails, building again runs only that class: the others are found in the
  cache.

Two params select tests. `filter` is a regular expression of class names
(the launcher's `--include-classname`). `tags` is a JUnit tag expression
(`--include-tag`). Bind them in the build request:

```sh
jolt build "text.test:filter='.*WordsTest',tags=fast"
jolt build text.test:parallel=true
```

The first command runs the tests tagged `fast` of the classes whose name
ends in `WordsTest`. The whole request is quoted for the shell, and the
filter's value is quoted again inside the request. The second runs one job
per test class.

A job `java.report` merges the JUnit reports into `<task>.xml`. That file
is the task's `report` artifact, placed at
`.jolt/out/<config>/<task>/report/<task>.xml`.

A failed test fails the build, with an error naming the task, the class
and the test as `<class>.<method>`. One failing class doesn't stop the
others: the other classes still run, and the report job still merges the
reports that were written. The merged report is also in the task's `junit`
artifact, a **session artifact**: one that Jolt places in `.jolt/out` from
the jobs that ran in this build, whether they succeeded or failed, and
never caches. After a failed test the `report` artifact isn't published,
and `junit` is where you find the report. (The rule gets this behavior by setting `keep_going = true` on
its `java.test` jobs and `after_failure = true` on `java.report`; see
[keep_going and after_failure](../reference/language.md#keep_going-and-after_failure).)

Example: `examples/java` in the Jolt repository has a library that uses
Guava, a program and JUnit Jupiter tests, one of them tagged.
