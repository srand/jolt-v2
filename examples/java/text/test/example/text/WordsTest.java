package example.text;

import static org.junit.jupiter.api.Assertions.assertEquals;

import org.junit.jupiter.api.Tag;
import org.junit.jupiter.api.Test;

class WordsTest {
  @Test
  void greetsOne() {
    assertEquals("Hello, Ada!", Words.greet("Ada"));
  }

  @Test
  void greetsThree() {
    assertEquals("Hello, Ada, Bob and Eve!", Words.greet("Ada, Bob,Eve"));
  }

  @Tag("fast")
  @Test
  void greetsNobody() {
    assertEquals("Hello!", Words.greet(" , "));
  }
}
