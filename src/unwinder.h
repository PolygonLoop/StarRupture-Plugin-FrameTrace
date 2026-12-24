#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstdint>
#include <vector>

// Walks a copied stack using each module's own unwind tables (.pdata/.xdata), without calling
// any Windows or Wine unwinding function. That matters: the sampler copies the game thread's
// stack while that thread is suspended, and the system's unwinder can take locks (the loader
// lock, under Wine) that the suspended thread might be holding, which would hang the game. This
// unwinder only reads memory: the stack copy, and module images. No symbols are needed; the
// report script turns the addresses into names afterwards.
namespace Unwinder
{
	struct Module
	{
		uint64_t base = 0;
		uint64_t end = 0;
		uint32_t timeDateStamp = 0;
		uint32_t imageSize = 0;
		const RUNTIME_FUNCTION* functions = nullptr; // the module's .pdata, sorted by BeginAddress
		uint32_t functionCount = 0;
		int index = -1;                              // stable id for the session file
		char name[64] = {};                          // file name only, UTF-8
	};

	class ModuleTable
	{
	public:
		// Re-reads the process's module list. Modules seen for the first time are appended to
		// `added` (for the session file); modules that went away are dropped. Must not be called
		// while the game thread is suspended (it uses system functions).
		void Refresh(std::vector<const Module*>& added);

		const Module* Find(uint64_t address) const;

	private:
		std::vector<Module*> m_modules; // sorted by base
		std::vector<Module*> m_retired; // kept so pointers stay valid
		int m_nextIndex = 0;
	};

	// A copy of a stack region: bytes [base, base + size) of the target thread's stack.
	struct StackCopy
	{
		uint64_t base = 0;
		size_t size = 0;
		const uint8_t* data = nullptr;
	};

	// Fills `out` with up to `maxDepth` instruction addresses, innermost first, starting from the
	// registers in `context`. Returns how many it found (at least 1 when context is valid).
	int Walk(const ModuleTable& modules, const CONTEXT& context, const StackCopy& stack, uint64_t* out, int maxDepth);
}
