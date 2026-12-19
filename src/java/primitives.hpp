// The primitives of the Java rules rule.java.library, rule.java.executable
// (JAVA-003) and rule.java.test (JAVA-004): java.compile, java.bin,
// java.list, java.test and java.report; java.artifacts, which Jolt
// performs itself, is in maven.hpp (JAVA-001).
//
// java.compile, java.bin, java.list and java.test run Jolt's Java helper:
// this executable, at HelperPath, which answers under that name
// (ProgramMain). For java.compile it runs the configuration's javac and
// packs the classes and resources into a jar with its entries in sorted
// order and a fixed timestamp; for java.bin it lays out the program's jars
// and launcher; for java.list and java.test it runs the JUnit Platform
// console launcher with the configuration's java, and turns its listing
// into class names and its reports into one JUnit XML report. java.report,
// which Jolt runs itself, merges a task's reports as googletest.report
// does (CXX-008).
#pragma once

#include "cmake/native.hpp"
#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"
#include "java/maven.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::java {

// java.compile, java.bin, java.list, java.test or java.report.
bool IsPrimitive(const std::string& kind);

// Whether a job of the kind runs the java toolchain's JDK: java.compile,
// java.list and java.test (JAVA-001 rule 2).
bool UsesJdk(const std::string& kind);

// Whether a job of the kind reads the jars of the java.artifacts job:
// those that use the JDK, and java.bin.
bool ReadsArtifacts(const std::string& kind);

const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The fields of a job that its rule doesn't set, which the evaluation of
// its task adds from the toolchain's lock (JAVA-003 rule 4): the paths, in
// the Maven layout, of the jars of its class path and of its processor
// path; and of the Maven artifacts of the task itself, the keys of the
// lock's entries (rule 3).
inline constexpr const char* MavenJarsField = "maven_jars";
inline constexpr const char* ProcessorJarsField = "processor_jars";

// The lock of a java toolchain, checked: its entries for a task's maven and
// processors, and for the Maven artifacts of the java artifacts of its
// dependencies, written <groupId>:<artifactId>:<version>[:<classifier>],
// with everything they depend on in the lock's graph.
struct ClassPath {
    std::vector<std::string> maven_jars;      // the jars' paths in the Maven layout, sorted
    std::vector<std::string> processor_jars;  // likewise
    std::vector<std::string> maven_keys;      // the lock's keys of the task's own maven
    std::vector<std::string> lib_names;       // the file names of maven_jars in a program's lib/ (rule 5)
    std::string console_jar;                  // with test, the console launcher's jar in the Maven layout
};
// An error names the entry and the toolchain and says to add it to the
// toolchain's artifacts and run jolt generate maven.lock (JAVA-003 rule 8); also for
// a lock that lacks junit-platform-console-standalone, or has one before
// 1.10, when test is set (JAVA-004 rule 7); with console_on_path too, the
// console launcher's jar is on the class path, as the test classes compile
// against it (JAVA-004 rule 2).
std::variant<ClassPath, std::string> ResolveClassPath(const Lock* lock, const std::string& toolchain, const std::string& task,
                                                      const std::vector<std::string>& maven, const std::vector<std::string>& processors,
                                                      const std::vector<std::string>& dep_maven, bool test, bool console_on_path);

// The file name of a Maven jar in a program's lib/ (JAVA-003 rule 5):
// <groupId>_<artifactId>-<version>[-<classifier>].jar.
std::string LibName(const Coordinate& c);

// The console launcher's Maven artifact (JAVA-004).
inline constexpr const char* ConsoleLauncher = "org.junit.platform:junit-platform-console-standalone";

// The command of a job of the kind (not java.report).
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// Where the helper is in a job's sandbox, and the placeholders of the
// helper, of the JDK's home and of the directory of the java.artifacts
// job's jars in its command.
inline constexpr const char* HelperPath = "/jolt/java/bin/jolt-java";
inline constexpr const char* HelperPlaceholder = "java.helper";
inline constexpr const char* HomePlaceholder = "java.home";
inline constexpr const char* RepositoryPlaceholder = "java.repository";

// The fields the session adds to a job that reads the jars of the
// java.artifacts job: that job's directory of jars; and to a job that uses
// a toolchain with artifacts, the lock's text, which the toolchain's
// identity covers (JAVA-001 rule 10).
inline constexpr const char* ArtifactsField = "java.artifacts";
// The field of a job whose toolchain's JDK a task provides (JAVA-001 rule
// 3): its home, a path of the task's outputs.
inline constexpr const char* TaskHomeField = "java.task_home";
inline constexpr const char* LockTextField = "java.lock";
// The field of a job that runs a Java program as a tool (JAVA-003 rule
// 6): the configuration of the tool task, whose java toolchain it gets.
inline constexpr const char* ToolConfigField = "java.tool_config";

// The java.test jobs a java.list job creates from its listing, one class
// name per line: one per class, named by it, which runs the class's tests
// and writes a report of its own (JAVA-004 rule 3). Their ids follow the
// list job's.
std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing);

// Why a job whose helper exited with exit_code failed: for java.test, the
// failed tests its report names as <class>.<method>; otherwise the
// output, javac's errors for java.compile.
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output);

// The helper's main, when this executable is started as jolt-java; nothing
// otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

// ---- the helper's parts, for tests

// The classes with tests in what the console launcher's discover printed
// with --details=flat: the class of each test's unique id ([class:<name>]
// or JUnit 4's [runner:<name>]), each once, in order.
std::vector<std::string> ListedClasses(const std::string& output);

// One JUnit XML report from the console launcher's reports (its legacy XML
// reporter's TEST-<engine>.xml files): a testsuite per class, named by it,
// with a testcase per test, named by its method without the parameter list
// (JAVA-004 rule 5); or why one can't be read.
std::variant<std::string, std::string> ConvertReports(const std::vector<std::string>& reports);

// A program's launcher (JAVA-003 rule 5): a shell script, or for os
// windows a .cmd script, that runs $JAVA_HOME/bin/java when JAVA_HOME is
// set and java on PATH otherwise, with jvm_flags, the jars of ../lib/<name>/
// relative to the launcher as its class path, main_class and its arguments
// (DSL-037 rule 10).
std::string Launcher(const std::string& os, const std::vector<std::string>& jvm_flags, const std::vector<std::string>& jars,
                     const std::string& main_class, const std::string& name);

// The jar of the classes below dir and of resources, entry by file: its
// entries in sorted order, after META-INF/MANIFEST.MF, all with one fixed
// timestamp, so that the same files give the same bytes (JAVA-003 rule
// 2). With main_class, the manifest's Main-Class, whose class file must be
// among the entries.
std::optional<std::string> WriteJar(const std::string& to, const std::string& dir, const std::vector<std::pair<std::string, std::string>>& resources,
                                    const std::string& main_class);

}  // namespace jolt::java
