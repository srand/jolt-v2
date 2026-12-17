// The average of total over count, truncated before it is widened.
double Average(int total, int count) {
  if (count == 0) {
    return 0;
  }
  double average = total / count;
  return average;
}
