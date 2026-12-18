package example.greeter;

import example.text.Words;

/** Prints a greeting of its arguments. */
public final class Main {
  private Main() {}

  public static void main(String[] args) {
    System.out.println(Words.greet(String.join(",", args)));
  }
}
