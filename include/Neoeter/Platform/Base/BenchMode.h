#ifndef __INC_NEOETER_BASE_BENCHMODE_H__
#define __INC_NEOETER_BASE_BENCHMODE_H__

namespace Neoeter::Bench
{
	// Present-path gate: OPENMT2_BENCH_NOLIMIT, parsed with the same
	// explicit switch rules as the client bench flags ("1", "true", "yes",
	// "on", case-insensitive, ASCII whitespace trimmed = on; unset, empty,
	// "0"/"false"/"no"/"off" or any other value = off) and latched on the
	// first query for the lifetime of the process.  Off by default: the GL /
	// GLES swap interval stays 1 and the Vulkan swapchain stays FIFO.  When
	// on: SDL_GL_SetSwapInterval(0) and a non-blocking Vulkan present mode
	// (MAILBOX, else IMMEDIATE, else FIFO fallback).
	bool NoLimit();

	// The switch parser itself, exposed for the unit test.
	bool ParseEnvSwitch(const char* value);
}

#endif // __INC_NEOETER_BASE_BENCHMODE_H__
