using Humanizer;

namespace Text {
    public static class Words {
        // "ada_lovelace" -> "Ada lovelace"
        public static string Name(string s) => s.Humanize(LetterCasing.Sentence);

        // 3 -> "three"
        public static string Count(int n) => n.ToWords();
    }
}
