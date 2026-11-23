#pragma once

// A suite that skipped an environment-dependent test must not report success;
// CTest maps this exit code to "Skipped". A suite that also failed returns 1,
// never this code, so a skip line cannot mask a real failure.
constexpr int kSkipExitCode = 77;

// Counts a skipped test and prints its SKIP: line.
void ReportSkip(const char* format, ...);

// Collapses failures to 1, and returns kSkipExitCode only when nothing failed.
int SuiteExitCode(int failures);
