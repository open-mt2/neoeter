#include <support/TestAssert.h>

#include <Neoeter/Platform/Base/BenchMode.h>

#include <cstdlib>
#include <cstring>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
	struct SwitchCase
	{
		const char* value;
		bool want;
	};

	// Latch check in a fresh child process: the value is read on the first
	// NoLimit() call and a later environment change must not flip it.  The
	// child exits 0 only when both the initial and the latched value match.
#ifndef _WIN32
	bool LatchInChild(const char* value, bool want)
	{
		const pid_t pid = fork();
		if (pid < 0)
			return false;
		if (pid == 0)
		{
			if (value == nullptr)
				unsetenv("OPENMT2_BENCH_NOLIMIT");
			else
				setenv("OPENMT2_BENCH_NOLIMIT", value, 1);
			const bool first = Neoeter::Bench::NoLimit();
			setenv("OPENMT2_BENCH_NOLIMIT", first ? "0" : "1", 1);
			const bool second = Neoeter::Bench::NoLimit();
			_exit((first == want && second == first) ? 0 : 1);
		}
		int status = 0;
		if (waitpid(pid, &status, 0) != pid)
			return false;
		return WIFEXITED(status) && WEXITSTATUS(status) == 0;
	}
#endif
}

int main()
{
	TEST_SECTION("bench env switch parsing");
	const SwitchCase cases[] = {
		{nullptr, false},
		{"", false},
		{"   ", false},
		{"\v\f", false},
		{"0", false},
		{"false", false},
		{"FALSE", false},
		{"no", false},
		{"off", false},
		{"bogus", false},
		{"10", false},
		{"1", true},
		{" true ", true},
		{"TRUE", true},
		{"Yes", true},
		{"on", true},
		{"\v1\f", true},
		{"\ton\n", true},
	};
	for (std::size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
		TEST_ASSERT_MSG(Neoeter::Bench::ParseEnvSwitch(cases[i].value) == cases[i].want,
						"OPENMT2_BENCH_NOLIMIT switch parsing is wrong for this value");
	TEST_PASS("switch parser: only 1/true/yes/on are on");

	TEST_SECTION("bench env latch");
#ifndef _WIN32
	const char* const latchValues[] = {nullptr, "", "0", "false", "off", "bogus", "1", " true ", "ON"};
	for (std::size_t i = 0; i < sizeof(latchValues) / sizeof(latchValues[0]); ++i)
	{
		const bool want = Neoeter::Bench::ParseEnvSwitch(latchValues[i]);
		TEST_ASSERT_MSG(LatchInChild(latchValues[i], want),
						"OPENMT2_BENCH_NOLIMIT must be latched on the first query");
	}
	TEST_PASS("OPENMT2_BENCH_NOLIMIT is latched on the first query");
#else
	TEST_INFO("latch child probe is POSIX-only; skipped on this platform");
#endif
	return 0;
}
