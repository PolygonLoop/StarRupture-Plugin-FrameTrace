#include "unwinder.h"

#include <psapi.h>

#include <algorithm>
#include <cstring>
#include <iterator>

#ifdef _MSC_VER
#define FT_TRY __try
#define FT_EXCEPT __except (EXCEPTION_EXECUTE_HANDLER)
#else
// MinGW (used only for syntax checks): no SEH keywords. The real build is MSVC.
#define FT_TRY if (true)
#define FT_EXCEPT else
#endif

namespace
{
	// x64 unwind operation codes (see "x64 exception handling" in the Windows documentation).
	enum : uint8_t
	{
		UWOP_PUSH_NONVOL = 0,
		UWOP_ALLOC_LARGE = 1,
		UWOP_ALLOC_SMALL = 2,
		UWOP_SET_FPREG = 3,
		UWOP_SAVE_NONVOL = 4,
		UWOP_SAVE_NONVOL_FAR = 5,
		UWOP_EPILOG = 6,
		UWOP_SAVE_XMM128 = 8,
		UWOP_SAVE_XMM128_FAR = 9,
		UWOP_PUSH_MACHFRAME = 10
	};
	constexpr uint8_t UNW_FLAG_CHAININFO_BIT = 0x4;
	constexpr int kRsp = 4;

	// Slots (16-bit units) an operation takes in the code array; the same rule Wine's own
	// unwinder uses.
	int SlotCount(uint8_t op, uint8_t info)
	{
		switch (op)
		{
		case UWOP_ALLOC_LARGE:     return info == 0 ? 2 : 3;
		case UWOP_SAVE_NONVOL:
		case UWOP_SAVE_XMM128:
		case UWOP_EPILOG:          return 2;
		case UWOP_SAVE_NONVOL_FAR:
		case UWOP_SAVE_XMM128_FAR: return 3;
		default:                   return 1;
		}
	}

	bool ReadStack(const Unwinder::StackCopy& stack, uint64_t address, uint64_t& value)
	{
		if (address < stack.base || address - stack.base + 8 > stack.size)
		{
			return false;
		}
		std::memcpy(&value, stack.data + (address - stack.base), 8);
		return true;
	}

	const RUNTIME_FUNCTION* LookupFunction(const Unwinder::Module& module, uint32_t rva)
	{
		const RUNTIME_FUNCTION* first = module.functions;
		const RUNTIME_FUNCTION* last = module.functions + module.functionCount;
		const RUNTIME_FUNCTION* found = std::upper_bound(first, last, rva,
			[](uint32_t value, const RUNTIME_FUNCTION& entry) { return value < entry.BeginAddress; });
		if (found == first)
		{
			return nullptr;
		}
		--found;
		if (rva >= found->EndAddress)
		{
			return nullptr; // between functions: a leaf without an entry
		}
		// An entry whose unwind data has the low bit set points at another entry (shared unwind data).
		for (int hops = 0; hops < 4 && (found->UnwindData & 1u); ++hops)
		{
			const uint32_t target = found->UnwindData & ~1u;
			if (target + sizeof(RUNTIME_FUNCTION) > module.imageSize)
			{
				return nullptr;
			}
			found = reinterpret_cast<const RUNTIME_FUNCTION*>(module.base + target);
		}
		return found;
	}

	// Undoes one function's prolog on `regs`, so regs[kRsp] points at its return address (or, for
	// a machine frame, sets `rip` and `rsp` directly). False if the data looks wrong.
	bool UndoProlog(const Unwinder::Module& module, const RUNTIME_FUNCTION* function, uint32_t rva,
		uint64_t (&regs)[16], const Unwinder::StackCopy& stack, uint64_t& rip, bool& machineFrame)
	{
		machineFrame = false;
		bool primary = true;
		const uint32_t offset = rva - function->BeginAddress; // where in the function we are

		for (int chain = 0; chain < 32; ++chain)
		{
			const uint32_t unwindRva = function->UnwindData & ~1u;
			if (unwindRva == 0 || unwindRva + 4 > module.imageSize)
			{
				return false;
			}
			const uint8_t* info = reinterpret_cast<const uint8_t*>(module.base + unwindRva);
			const uint8_t flags = info[0] >> 3;
			const uint8_t count = info[2];
			const uint8_t frameRegister = info[3] & 0x0F;
			const uint8_t frameOffset = info[3] >> 4;
			if (unwindRva + 4u + count * 2u > module.imageSize)
			{
				return false;
			}
			const uint16_t* codes = reinterpret_cast<const uint16_t*>(info + 4);

			// An operation has run once execution is at or past its CodeOffset. Chained entries
			// describe code that has fully run.
			auto hasRun = [&](uint16_t code) { return !primary || offset >= (code & 0xFFu); };

			// Base for the "save" operations: the frame register once it is set up, else RSP.
			uint64_t frame = regs[kRsp];
			if (frameRegister != 0)
			{
				bool frameSet = !primary;
				for (int i = 0; i < count && !frameSet;)
				{
					const uint8_t op = (codes[i] >> 8) & 0x0F;
					if (op == UWOP_SET_FPREG && hasRun(codes[i]))
					{
						frameSet = true;
					}
					i += SlotCount(op, static_cast<uint8_t>(codes[i] >> 12));
				}
				if (frameSet)
				{
					frame = regs[frameRegister] - static_cast<uint64_t>(frameOffset) * 16;
				}
			}

			for (int i = 0; i < count;)
			{
				const uint16_t code = codes[i];
				const uint8_t op = (code >> 8) & 0x0F;
				const uint8_t opInfo = static_cast<uint8_t>(code >> 12);
				const int slots = SlotCount(op, opInfo);
				if (i + slots > count)
				{
					return false;
				}
				if (hasRun(code))
				{
					uint64_t value = 0;
					switch (op)
					{
					case UWOP_PUSH_NONVOL:
						if (!ReadStack(stack, regs[kRsp], value)) return false;
						regs[opInfo] = value;
						regs[kRsp] += 8;
						break;
					case UWOP_ALLOC_LARGE:
						regs[kRsp] += opInfo == 0
							? static_cast<uint64_t>(codes[i + 1]) * 8
							: (static_cast<uint64_t>(codes[i + 1]) | (static_cast<uint64_t>(codes[i + 2]) << 16));
						break;
					case UWOP_ALLOC_SMALL:
						regs[kRsp] += static_cast<uint64_t>(opInfo) * 8 + 8;
						break;
					case UWOP_SET_FPREG:
						regs[kRsp] = regs[frameRegister] - static_cast<uint64_t>(frameOffset) * 16;
						break;
					case UWOP_SAVE_NONVOL:
						if (!ReadStack(stack, frame + static_cast<uint64_t>(codes[i + 1]) * 8, value)) return false;
						regs[opInfo] = value;
						break;
					case UWOP_SAVE_NONVOL_FAR:
						if (!ReadStack(stack, frame + (static_cast<uint64_t>(codes[i + 1]) | (static_cast<uint64_t>(codes[i + 2]) << 16)), value)) return false;
						regs[opInfo] = value;
						break;
					case UWOP_PUSH_MACHFRAME:
					{
						// Interrupt/exception frame: RIP and RSP were pushed by the CPU.
						const uint64_t at = regs[kRsp] + (opInfo ? 8 : 0);
						uint64_t newRip = 0;
						uint64_t newRsp = 0;
						if (!ReadStack(stack, at, newRip) || !ReadStack(stack, at + 24, newRsp)) return false;
						rip = newRip;
						regs[kRsp] = newRsp;
						machineFrame = true;
						return true;
					}
					default:
						break; // XMM saves and epilog descriptions don't affect the walk
					}
				}
				i += slots;
			}

			if (!(flags & UNW_FLAG_CHAININFO_BIT))
			{
				return true;
			}
			// The chained entry follows the code array, aligned to an even number of slots.
			const size_t chainAt = unwindRva + 4u + ((count + 1u) & ~1u) * 2u;
			if (chainAt + sizeof(RUNTIME_FUNCTION) > module.imageSize)
			{
				return false;
			}
			function = reinterpret_cast<const RUNTIME_FUNCTION*>(module.base + chainAt);
			primary = false;
		}
		return false;
	}

	void WalkUnguarded(const Unwinder::ModuleTable& modules, const CONTEXT& context,
		const Unwinder::StackCopy& stack, uint64_t* out, int maxDepth, volatile int& depth)
	{
		uint64_t regs[16] = {
			context.Rax, context.Rcx, context.Rdx, context.Rbx, context.Rsp, context.Rbp, context.Rsi, context.Rdi,
			context.R8, context.R9, context.R10, context.R11, context.R12, context.R13, context.R14, context.R15
		};
		uint64_t rip = context.Rip;
		depth = 0;

		while (depth < maxDepth && rip != 0)
		{
			out[depth] = rip;
			const bool innermost = depth == 0;
			depth = depth + 1;

			const Unwinder::Module* module = modules.Find(innermost ? rip : rip - 1);
			if (!module)
			{
				break; // code outside any known module: can't unwind further
			}
			const uint32_t rva = static_cast<uint32_t>(rip - module->base);
			const uint64_t previousRsp = regs[kRsp];

			const RUNTIME_FUNCTION* function = LookupFunction(*module, innermost ? rva : rva - 1);
			bool machineFrame = false;
			if (function && !UndoProlog(*module, function, rva, regs, stack, rip, machineFrame))
			{
				break;
			}
			if (!machineFrame)
			{
				// Without an entry the function is a leaf: its return address is at RSP.
				uint64_t returnAddress = 0;
				if (!ReadStack(stack, regs[kRsp], returnAddress))
				{
					break;
				}
				regs[kRsp] += 8;
				rip = returnAddress;
			}
			if (regs[kRsp] <= previousRsp && !machineFrame)
			{
				break; // no progress: corrupt data, stop rather than loop
			}
		}
	}
	struct ImageInfo
	{
		uint32_t timeDateStamp;
		uint32_t imageSize;
		uint32_t pdataRva;
		uint32_t pdataSize;
	};

	// Reads a module's headers. SEH-guarded: the module can unload while it is read.
	bool ReadImageInfo(uint64_t base, ImageInfo& info)
	{
		FT_TRY
		{
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE)
			{
				return false;
			}
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
			{
				return false;
			}
			info.timeDateStamp = nt->FileHeader.TimeDateStamp;
			info.imageSize = nt->OptionalHeader.SizeOfImage;
			const IMAGE_DATA_DIRECTORY& pdata = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
			info.pdataRva = pdata.VirtualAddress;
			info.pdataSize = pdata.Size;
			return true;
		}
		FT_EXCEPT
		{
			return false;
		}
	}
}

namespace Unwinder
{
	void ModuleTable::Refresh(std::vector<const Module*>& added)
	{
		HMODULE handles[1024];
		DWORD needed = 0;
		if (!::K32EnumProcessModules(::GetCurrentProcess(), handles, sizeof(handles), &needed))
		{
			return;
		}
		const size_t count = (std::min)(static_cast<size_t>(needed / sizeof(HMODULE)), std::size(handles));

		std::vector<Module*> current;
		current.reserve(count);
		for (size_t i = 0; i < count; ++i)
		{
			const uint64_t base = reinterpret_cast<uint64_t>(handles[i]);
			ImageInfo info = {};
			if (!ReadImageInfo(base, info))
			{
				continue;
			}

			// Known already (same base, same image)?
			Module* known = nullptr;
			for (Module* module : m_modules)
			{
				if (module->base == base && module->timeDateStamp == info.timeDateStamp && module->imageSize == info.imageSize)
				{
					known = module;
					break;
				}
			}
			if (known)
			{
				current.push_back(known);
				continue;
			}

			auto* module = new Module();
			module->base = base;
			module->end = base + info.imageSize;
			module->timeDateStamp = info.timeDateStamp;
			module->imageSize = info.imageSize;
			if (info.pdataRva != 0 && info.pdataSize >= sizeof(RUNTIME_FUNCTION)
				&& static_cast<uint64_t>(info.pdataRva) + info.pdataSize <= info.imageSize)
			{
				module->functions = reinterpret_cast<const RUNTIME_FUNCTION*>(base + info.pdataRva);
				module->functionCount = info.pdataSize / sizeof(RUNTIME_FUNCTION);
			}
			wchar_t wideName[MAX_PATH] = {};
			if (::K32GetModuleBaseNameW(::GetCurrentProcess(), handles[i], wideName, MAX_PATH) == 0)
			{
				wcscpy_s(wideName, L"unknown");
			}
			::WideCharToMultiByte(CP_UTF8, 0, wideName, -1, module->name, sizeof(module->name) - 1, nullptr, nullptr);
			for (char* c = module->name; *c; ++c)
			{
				if (*c == ' ')
				{
					*c = '_'; // the session file separates fields with spaces
				}
			}
			module->index = m_nextIndex++;
			current.push_back(module);
			added.push_back(module);
		}

		for (Module* module : m_modules)
		{
			if (std::find(current.begin(), current.end(), module) == current.end())
			{
				m_retired.push_back(module);
			}
		}
		std::sort(current.begin(), current.end(), [](const Module* a, const Module* b) { return a->base < b->base; });
		m_modules.swap(current);
	}

	const Module* ModuleTable::Find(uint64_t address) const
	{
		auto it = std::upper_bound(m_modules.begin(), m_modules.end(), address,
			[](uint64_t value, const Module* module) { return value < module->base; });
		if (it == m_modules.begin())
		{
			return nullptr;
		}
		--it;
		return address < (*it)->end ? *it : nullptr;
	}

	int Walk(const ModuleTable& modules, const CONTEXT& context, const StackCopy& stack, uint64_t* out, int maxDepth)
	{
		if (maxDepth <= 0)
		{
			return 0;
		}
		out[0] = context.Rip;
		volatile int depth = 1;
		FT_TRY
		{
			WalkUnguarded(modules, context, stack, out, maxDepth, depth);
		}
		FT_EXCEPT
		{
			// A module unloaded under us, or unreadable unwind data: keep what was found.
		}
		return depth > 0 ? depth : 1;
	}
}
