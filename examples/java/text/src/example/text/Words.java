package example.text;

import com.google.common.base.Joiner;
import com.google.common.base.Splitter;
import java.util.ArrayList;
import java.util.List;

/** Greets a comma-separated list of names. */
public final class Words {
  private Words() {}

  /** The names of a comma-separated list, trimmed, without empty ones. */
  public static List<String> names(String list) {
    return Splitter.on(',').trimResults().omitEmptyStrings().splitToList(list);
  }

  /** "Hello, a, b and c!" for the names of list. */
  public static String greet(String list) {
    List<String> names = new ArrayList<>(names(list));
    if (names.isEmpty()) {
      return "Hello!";
    }
    String last = names.remove(names.size() - 1);
    if (names.isEmpty()) {
      return "Hello, " + last + "!";
    }
    return "Hello, " + Joiner.on(", ").join(names) + " and " + last + "!";
  }
}
