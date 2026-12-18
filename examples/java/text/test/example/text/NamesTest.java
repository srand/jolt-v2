package example.text;

import static org.junit.jupiter.api.Assertions.assertEquals;

import java.util.List;
import org.junit.jupiter.api.Test;

class NamesTest {
  @Test
  void trimsAndSkipsEmptyNames() {
    assertEquals(List.of("Ada", "Bob"), Words.names(" Ada,, Bob "));
  }
}
