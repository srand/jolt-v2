@PYTHON-002
Feature: Run pytest with rule.pytest and publish a JUnit report
  As a developer or CI pipeline
  I want my Python tests run with pytest from the configuration's python toolchain
  So that failed tests are named, passing test files are cached, and every run leaves a JUnit report

  Background:
    Given the configuration "linux-amd64" names the python toolchain "py312", whose packages file pins pytest and its dependencies (PYTHON-001)
    And "calc/calc.py" is a module, "calc/tests/test_add.py" holds the tests test_one and test_two, and "calc/tests/test_div.py" holds the test test_zero, which reads "calc/tests/data/cases.json"
    And "calc/jolt.build" contains:
      """
      task calc.test {
        param parallel: bool = false
        param filter: string = ""
        use rule.pytest {
          sources  = glob("**/*.py")
          data     = ["tests/data/cases.json"]
          parallel = parallel
          filter   = filter
        }
      }
      """

  @PYTHON-002-S01
  Scenario: Without parallel, one job runs every test
    When the user runs "jolt build calc.test@linux-amd64"
    Then one pytest.test job runs python -m pytest -p no:cacheprovider in "calc" with the environment of "py312"
    And the report artifact of "calc.test" holds "calc.test.xml" with test_one, test_two and test_zero

  @PYTHON-002-S02
  Scenario: With parallel, a listing job creates one job per test file
    When the user runs "jolt build calc.test:parallel=true@linux-amd64"
    Then one pytest.list job runs pytest --collect-only and creates the pytest.test jobs "tests/test_add.py" and "tests/test_div.py"
    And "calc.test.xml" holds every test of both files

  @PYTHON-002-S03
  Scenario: A failed test fails the build and is named
    Given test_zero fails
    When the user runs "jolt build calc.test:parallel=true@linux-amd64"
    Then the pytest.test job "tests/test_div.py" fails
    And the build's error names "calc.test", "tests/test_div.py" and "tests/test_div.py::test_zero"

  @PYTHON-002-S04
  Scenario: Repeating a failed build runs only the failed file again
    Given "jolt build calc.test:parallel=true@linux-amd64" failed because test_zero failed
    When the user runs "jolt build calc.test:parallel=true@linux-amd64" again without changes
    Then the pytest.test job "tests/test_add.py" is found in the cache and only "tests/test_div.py" runs

  @PYTHON-002-S05
  Scenario: A configuration without a python toolchain can't run pytest
    Given the configuration "linux-amd64" has toolchain = "gcc"
    When the user runs "jolt build calc.test@linux-amd64"
    Then the build fails with an evaluation error naming "calc.test", rule.pytest and the configuration "linux-amd64"

  @PYTHON-002-S06
  Scenario: A python toolchain without pytest is an evaluation error
    Given the packages file of "py312" has no entry for pytest
    When the user runs "jolt build calc.test@linux-amd64"
    Then the build fails with an evaluation error naming "calc.test" and the toolchain "py312", saying that its packages don't include pytest

  @PYTHON-002-S07
  Scenario: A test that reads an undeclared file fails its job
    Given the use block of rule.pytest in "calc.test" sets data = []
    When the user runs "jolt build --audit calc.test@linux-amd64"
    Then the pytest.test job fails with the sandbox's error naming "calc/tests/data/cases.json" and the access read

  @PYTHON-002-S08
  Scenario: pytest writes nothing into the workspace
    When the user runs "jolt build calc.test@linux-amd64"
    Then the job succeeds without a sandbox violation
    And "calc" holds no ".pytest_cache" and no "__pycache__" directory

  @PYTHON-002-S09
  Scenario: A filter forwarded from the command line selects tests
    When the user runs "jolt build calc.test:filter='one'@linux-amd64"
    Then pytest runs with -k one
    And "calc.test.xml" holds test_one only

  @PYTHON-002-S10
  Scenario: No collected test is not a failure
    Given the use block of rule.pytest in "calc.test" sets markers = "slow" and no test is marked slow
    When the user runs "jolt build calc.test@linux-amd64"
    Then pytest exits with status 5 and the build succeeds
    And "calc.test.xml" holds no test case
