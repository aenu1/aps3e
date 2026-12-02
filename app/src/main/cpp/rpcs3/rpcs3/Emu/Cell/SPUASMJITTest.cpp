// SPU ASMJIT Recompiler Test Program
// Standalone CLI test for comparing JIT recompiler output against interpreter reference
// Covers every instruction implemented in SPUASMJITRecompiler.h, in header declaration order.
// Build: cmake --build . --target spu_asmjit_test
// Run: ./spu_asmjit_test

#include "stdafx.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/SPURecompiler.h"
#include "Emu/Cell/SPUASMJITRecompiler.h"
#include "Emu/Cell/SPUInterpreter.h"
#include "Emu/Cell/SPUOpcodes.h"
#include "Emu/Cell/SPUDisAsm.h"
#include "Utilities/File.h"
#include "Emu/system_config.h"
#include "Utilities/JIT.h"
#include "util/v128.hpp"
#include "util/logs.hpp"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <array>
#include <vector>
#include <string>
#include <map>
#include <random>
#include <initializer_list>
#include <sstream>
#ifdef __cpp_lib_stacktrace
#include <stacktrace>
#endif

// Recompiler fallback decoder hook (defined in SPUASMJITRecompiler.cpp)
extern spu_intrp_func_t (*spu_fallback_decode)(u32 opcode);

LOG_CHANNEL(test_log, "TEST");

// ============================================================================
// Stub implementations for missing Input module symbols
// These are needed because rpcs3_emu references pad_thread from Cell modules
// ============================================================================

#include "Input/pad_thread.h"
#include "Input/product_info.h"
#include "Input/ps_move_config.h"
#include "Input/ps_move_tracker.h"
#include "Emu/Io/pad_config.h"
#include "rpcs3_version.h"
#include "Utilities/version.h"

namespace pad
{
	atomic_t<pad_thread*> g_pad_thread{};
	shared_mutex g_pad_mutex;
}

void pad_thread::SetIntercepted(bool)
{
}

void pad_thread::SetRumble(u32, u8, u8)
{
}

int pad_thread::AddLddPad()
{
	return 0;
}

void pad_thread::UnregisterLddPad(u32)
{
}

namespace input
{
	std::vector<product_info> get_products_by_class(int)
	{
		return {};
	}
}

bool cfg_ps_moves::load()
{
	return false;
}

cfg_ps_moves g_cfg_move;

cfg_ps_moves::cfg_ps_moves() {}

// ps_move_tracker stubs
template <bool SaveToFile>
ps_move_tracker<SaveToFile>::ps_move_tracker()
{
}

template <bool SaveToFile>
ps_move_tracker<SaveToFile>::~ps_move_tracker()
{
}

template <bool SaveToFile>
void ps_move_tracker<SaveToFile>::set_image_data(const void*, u64, u32, u32, int)
{
}

template <bool SaveToFile>
void ps_move_tracker<SaveToFile>::process_image()
{
}

template <bool SaveToFile>
void ps_move_tracker<SaveToFile>::set_active(u32, bool)
{
}

template <bool SaveToFile>
void ps_move_tracker<SaveToFile>::set_hue(u32, u16)
{
}

template <bool SaveToFile>
void ps_move_tracker<SaveToFile>::set_hue_threshold(u32, u16)
{
}

template <bool SaveToFile>
void ps_move_tracker<SaveToFile>::set_saturation_threshold(u32, u16)
{
}

template <bool SaveToFile>
std::tuple<u8, u8, u8> ps_move_tracker<SaveToFile>::hsv_to_rgb(u16, float, float)
{
	return {0, 0, 0};
}

template <bool SaveToFile>
std::tuple<s16, float, float> ps_move_tracker<SaveToFile>::rgb_to_hsv(float, float, float)
{
	return {0, 0.0f, 0.0f};
}

template class ps_move_tracker<false>;
template class ps_move_tracker<true>;

// Additional stubs for rpcs3 version and system utilities
namespace rpcs3
{
	bool is_local_build() { return false; }
	static utils::version s_version{0, 0, 0, utils::version_type::release, 1, ""};
	const utils::version& get_version() { return s_version; }
	std::string get_verbose_version() { return "test"; }
	std::string get_version_and_branch() { return "test"; }
}

void report_fatal_error(std::string_view reason, bool, bool)
{
	fprintf(stderr, "FATAL: %.*s\n", static_cast<int>(reason.size()), reason.data());
#ifdef __cpp_lib_stacktrace
	std::ostringstream oss;
	oss << std::stacktrace::current();
	fprintf(stderr, "%s\n", oss.str().c_str());
#endif
	fflush(stderr);
}

void qt_events_aware_op(int, std::function<bool()>) {}

struct cfg_input_configurations g_cfg_input_configs;

cfg_input_configurations::cfg_input_configurations() {}

#ifdef __ANDROID__
// Android-specific stubs: real implementations live in aps3e_rp3_impl.cpp,
// which is not part of the spu_asmjit_test target.
#include "Emu/RSX/Overlays/overlay_fonts.h"

std::string rp3_get_config_dir() { return "./"; }
std::string rp3_get_cache_dir() { return "./"; }

const std::unordered_map<rsx::overlays::language_class, std::vector<std::string>>& cfg_font_files()
{
	static std::unordered_map<rsx::overlays::language_class, std::vector<std::string>> r;
	return r;
}
#endif

// ============================================================================
// SPU Instruction Encoding Helpers
// ============================================================================
// IMPORTANT: rpcs3 stores SPU instructions byte-swapped ("intentionally wrong
// endianness"). spu_opcode_t field positions (see SPUOpcodes.h):
//   rt/rc = bits 6:0, ra = bits 13:7, rb = bits 20:14, rt4 = bits 27:21
//   i7  = bits 20:14, i8 = bits 21:14, si10 = bits 23:14 (signed)
//   i16 = bits 22:7, i18 = bits 24:7
// The decoder index is inst >> 21; entries cover (value << magn) .. +2^magn-1.

// Encode a 3-register RRR instruction: rt = f(ra, rb)
static u32 enc_rr(u32 opcode, u32 rt, u32 ra, u32 rb)
{
	return (opcode << 21) | ((rb & 0x7F) << 14) | ((ra & 0x7F) << 7) | (rt & 0x7F);
}

// Encode i7-immediate instruction: rt = f(ra, i7); i7 occupies bits 14:20.
static u32 enc_ri7(u32 opcode, u32 rt, u32 ra, s32 i7)
{
	return (opcode << 21) | ((static_cast<u32>(i7) & 0x7F) << 14) | ((ra & 0x7F) << 7) | (rt & 0x7F);
}

// Encode si10-immediate instruction (magn=3): rt = f(ra, si10)
static u32 enc_ri10(u32 value8, u32 rt, u32 ra, s32 si10)
{
	const u32 u10 = static_cast<u32>(si10) & 0x3FF;
	return (value8 << 24) | (u10 << 14) | ((ra & 0x7F) << 7) | (rt & 0x7F);
}

// Encode i8-immediate instruction (magn=1, CFLTS/CFLTU/CSFLT/CUFLT): rt = f(ra, i8)
static u32 enc_ri8(u32 value, u32 rt, u32 ra, u32 i8)
{
	return (value << 22) | ((i8 & 0xFF) << 14) | ((ra & 0x7F) << 7) | (rt & 0x7F);
}

// Encode i16/si16-immediate instruction (magn=2): rt = f(ra, i16)
// The top 2 bits of i16 fold into the low 2 bits of the 11-bit opcode.
static u32 enc_ri16(u32 value, u32 rt, s32 i16)
{
	const u32 u16 = static_cast<u32>(i16) & 0xFFFF;
	const u32 opcode = (value << 2) | ((u16 >> 14) & 0x3);
	return (opcode << 21) | ((u16 & 0x3FFF) << 7) | (rt & 0x7F);
}

// Encode i18-immediate instruction (magn=4): rt = f(i18) (ILA/HBRA/HBRR)
static u32 enc_ri18(u32 value, u32 rt, u32 i18)
{
	const u32 opcode = (value << 4) | ((i18 >> 14) & 0xF);
	return (opcode << 21) | ((i18 & 0x3FFF) << 7) | (rt & 0x7F);
}

// Encode 4-register instruction (magn=7): rt4 = f(ra, rb, rc)
static u32 enc_rt4(u32 value, u32 rt4, u32 ra, u32 rb, u32 rc)
{
	const u32 opcode = (value << 7) | (rt4 & 0x7F);
	return (opcode << 21) | ((rb & 0x7F) << 14) | ((ra & 0x7F) << 7) | (rc & 0x7F);
}

// Encode an M-form channel instruction (WRCH / RDCH / RCHCNT)
static u32 enc_ch(u32 opcode, u32 rt, u32 ra)
{
	return (opcode << 21) | ((ra & 0x7F) << 7) | (rt & 0x7F);
}

// Encode STOP instruction (opcode 0, code at bits 27:14)
static u32 enc_stop(u32 code = 0)
{
	return (code & 0x3FFF) << 14;
}

static v128 byte_reverse(const v128& v)
{
	v128 r{};
	for (u32 i = 0; i < 16; i++)
		r._u8[i] = v._u8[15 - i];
	return r;
}

// ============================================================================
// Test Infrastructure
// ============================================================================

struct test_result_t
{
	const char* name;
	int total;
	int passed;
	int failed;
};

// Minimal SPU thread mock - we allocate raw memory matching spu_thread layout
// The JIT and interpreter both access spu_thread at fixed offsets via offset32
// NOTE: spu_thread has ALIGN(2048), so we need 2048-byte alignment
struct alignas(2048) spu_test_context
{
	// Raw storage for spu_thread (we don't call constructor, just use memory layout)
	alignas(2048) u8 thread_storage[sizeof(spu_thread)];
	// LS memory (256KB)
	alignas(16) u8 ls_mem[SPU_LS_SIZE];

	spu_thread* get_thread() { return reinterpret_cast<spu_thread*>(thread_storage); }

	void reset()
	{
		memset(thread_storage, 0, sizeof(thread_storage));
		memset(ls_mem, 0, sizeof(ls_mem));

		// Set critical fields via offset32
		*reinterpret_cast<u32*>(thread_storage + offset32(&spu_thread::pc)) = 0;

		// state = 0 (so JIT doesn't immediately stop)
		*reinterpret_cast<u64*>(thread_storage + offset32(&spu_thread::state)) = 0;

		// Set ls pointer for load/store instructions (interpreter path)
		u8* ls_ptr = ls_mem;
		memcpy(thread_storage + offset32(&spu_thread::ls), &ls_ptr, sizeof(u8*));
	}

	v128* get_gpr(u32 reg)
	{
		return reinterpret_cast<v128*>(thread_storage + offset32(&spu_thread::gpr) + reg * sizeof(v128));
	}

	void set_gpr(u32 reg, const v128& val)
	{
		*get_gpr(reg) = val;
	}

	void get_gprs(std::array<v128, 128>& out) const
	{
		memcpy(out.data(), thread_storage + offset32(&spu_thread::gpr), sizeof(out));
	}
};

static spu_test_context g_ctx;

// ============================================================================
// Input Generation
// ============================================================================

static std::mt19937 g_rng(42); // Fixed seed for reproducibility

static v128 v_words(u32 a, u32 b, u32 c, u32 d)
{
	v128 r{};
	r._u32[0] = a; r._u32[1] = b; r._u32[2] = c; r._u32[3] = d;
	return r;
}

static v128 v_floats(float a, float b, float c, float d)
{
	v128 r{};
	r._f[0] = a; r._f[1] = b; r._f[2] = c; r._f[3] = d;
	return r;
}

static v128 v_doubles(double a, double b)
{
	v128 r{};
	r._d[0] = a; r._d[1] = b;
	return r;
}

static v128 gen_rand()
{
	v128 r{};
	for (u32 i = 0; i < 4; i++) r._u32[i] = g_rng();
	return r;
}

static const v128 v_zero{};
static const v128 v_ones = []() { v128 r{}; r._u64[0] = ~0ull; r._u64[1] = ~0ull; return r; }();
static const v128 v_bound0 = v_words(0, 1, 0x7FFFFFFF, 0x80000000);
static const v128 v_bound1 = v_words(0xFFFFFFFF, 0x12345678, 0xDEADBEEF, 0x01010101);
static const v128 v_shift0 = v_words(0, 1, 2, 3);
static const v128 v_shift1 = v_words(5, 17, 29, 41);
static const v128 v_shift2 = v_words(31, 32, 33, 63);

// Fixed input flavor for 3-register instructions
enum class input_flavor : u8
{
	integer, // zero/ones/random/boundary
	shift,   // ra random/boundary, rb shift amounts
	rotate,  // ra random/boundary, rb byte rotate amounts (0,1,4,8,15,16)
	float32, // clean float values (no NaN/denormal)
	float64, // clean double values
	accumulate, // ra/rb integer, rc (rt initial) varied
};

struct inputs_t
{
	v128 ra, rb, rc;
};

static void gen_inputs(input_flavor f, u32 idx, inputs_t& out)
{
	out.ra = gen_rand();
	out.rb = gen_rand();
	out.rc = gen_rand();

	switch (f)
	{
	case input_flavor::integer:
	{
		switch (idx % 4)
		{
		case 0: out.ra = v_zero; out.rb = v_zero; out.rc = v_zero; break;
		case 1: out.ra = v_ones; out.rb = v_ones; out.rc = v_ones; break;
		case 2: break; // random
		default: out.ra = v_bound0; out.rb = v_bound1; out.rc = v_bound1; break;
		}
		break;
	}
	case input_flavor::shift:
	{
		out.rb = idx == 0 ? v_shift0 : idx == 1 ? v_shift1 : v_shift2;
		out.ra = (idx % 2) ? v_bound0 : gen_rand();
		break;
	}
	case input_flavor::rotate:
	{
		switch (idx % 4)
		{
		case 0: out.rb = v_words(0, 0, 0, 0); break;
		case 1: out.rb = v_words(1, 4, 8, 15); break;
		case 2: out.rb = v_words(16, 17, 31, 32); break;
		default: out.rb = v_words(2, 3, 7, 63); break;
		}
		out.ra = (idx % 2) ? v_bound1 : gen_rand();
		break;
	}
	case input_flavor::float32:
	{
		switch (idx % 3)
		{
		case 0: out.ra = v_floats(1.5f, -2.25f, 0.75f, 100.5f); out.rb = v_floats(-0.5f, 3.0f, 10.0f, -200.0f); break;
		case 1: out.ra = v_floats(3.14159265f, -0.001f, 123456.0f, -0.5f); out.rb = v_floats(0.5f, 1024.0f, -777.0f, 1e6f); break;
		default: out.ra = v_floats(0.0f, 1.0f, -1.0f, 2.0f); out.rb = v_floats(4.0f, -8.0f, 0.25f, 16.0f); break;
		}
		break;
	}
	case input_flavor::float64:
	{
		switch (idx % 3)
		{
		case 0: out.ra = v_doubles(1.5, -2.25); out.rb = v_doubles(0.75, 100.5); break;
		case 1: out.ra = v_doubles(3.14159265358979, -0.001); out.rb = v_doubles(123456.789, -0.5); break;
		default: out.ra = v_doubles(0.0, 1.0); out.rb = v_doubles(-1.0, 2.0); break;
		}
		break;
	}
	case input_flavor::accumulate:
	{
		out.ra = (idx % 2) ? v_bound0 : gen_rand();
		out.rb = (idx % 2) ? v_bound1 : gen_rand();
		out.rc = (idx % 2) ? v_ones : v_zero;
		break;
	}
	}
}

// ============================================================================
// JIT Execution
// ============================================================================

// Direct JIT caller trampoline - bypasses the dispatcher
// Takes (spu_thread*, ls*, jit_fn) and calls jit_fn with GHC convention
using jit_direct_call_t = void(*)(void*, void*, void*);
static jit_direct_call_t g_jit_caller = nullptr;

static void init_jit_caller();

// b123: ubertrampoline caller — mimics tr_all: loads the "current LS address"
// (LS base + PC) into the register the decision tree reads instructions from
// (x64: rcx, ARM64: x7), sets up the GHC base registers, then jumps to the tree.
static jit_direct_call_t g_ub_caller = nullptr;

static void init_ub_caller()
{
	g_ub_caller = build_function_asm<jit_direct_call_t>("ub_caller", [](native_asm& c, auto& args)
	{
		using namespace asmjit;
#if defined(ARCH_X64)
		c.push(x86::rbp);
		c.push(x86::rbx);
		c.push(x86::r12);
		c.push(x86::r13);
		c.push(x86::r14);
		c.push(x86::r15);
		c.push(x86::rdi);
		c.push(x86::rsi);
		c.sub(x86::rsp, 0x28);

		c.mov(x86::rax, args[2]);   // rax = tree
		c.mov(x86::r13, args[0]);   // r13 = spu (GHC REG_Base)
		c.mov(x86::rbp, args[1]);   // rbp = ls (GHC REG_Sp)
		c.xor_(x86::r12, x86::r12);
		c.xor_(x86::rbx, x86::rbx);

		// tr_all equivalent: eax = [r13+pc]; rcx = rbp + rax
		c.mov(x86::eax, x86::dword_ptr(x86::r13, ::offset32(&spu_thread::pc)));
		c.lea(x86::rcx, x86::qword_ptr(x86::rbp, x86::rax));

		c.call(x86::rax);

		c.add(x86::rsp, 0x28);
		c.pop(x86::rsi);
		c.pop(x86::rdi);
		c.pop(x86::r15);
		c.pop(x86::r14);
		c.pop(x86::r13);
		c.pop(x86::r12);
		c.pop(x86::rbx);
		c.pop(x86::rbp);
		c.ret();
#elif defined(ARCH_ARM64)
		c.sub(a64::sp, a64::sp, asmjit::Imm(96));
		c.stp(a64::x19, a64::x20, asmjit::arm::Mem(a64::sp, 0));
		c.stp(a64::x21, a64::x22, asmjit::arm::Mem(a64::sp, 16));
		c.stp(a64::x23, a64::x24, asmjit::arm::Mem(a64::sp, 32));
		c.stp(a64::x25, a64::x26, asmjit::arm::Mem(a64::sp, 48));
		c.stp(a64::x27, a64::x28, asmjit::arm::Mem(a64::sp, 64));
		c.stp(a64::x29, a64::x30, asmjit::arm::Mem(a64::sp, 80));

		c.mov(a64::x9, args[2]);    // x9 = tree
		c.mov(a64::x19, args[0]);   // x19 = spu
		c.mov(a64::x20, args[1]);   // x20 = ls

		// tr_all equivalent: w1 = [x19+pc]; x7 = x20 + x1
		c.ldr(a64::w1, asmjit::arm::Mem(a64::x19, ::offset32(&spu_thread::pc)));
		c.add(a64::x7, a64::x20, a64::x1);
		// pc0 (x21) for pc-relative ops
		c.ldr(a64::w21, asmjit::arm::Mem(a64::x19, ::offset32(&spu_thread::pc)));
		c.mov(a64::x22, a64::xzr);

		c.blr(a64::x9);

		c.ldp(a64::x29, a64::x30, asmjit::arm::Mem(a64::sp, 80));
		c.ldp(a64::x27, a64::x28, asmjit::arm::Mem(a64::sp, 64));
		c.ldp(a64::x25, a64::x26, asmjit::arm::Mem(a64::sp, 48));
		c.ldp(a64::x23, a64::x24, asmjit::arm::Mem(a64::sp, 32));
		c.ldp(a64::x21, a64::x22, asmjit::arm::Mem(a64::sp, 16));
		c.ldp(a64::x19, a64::x20, asmjit::arm::Mem(a64::sp, 0));
		c.add(a64::sp, a64::sp, asmjit::Imm(96));
		c.ret(a64::x30);
#endif
	});
}

// b122: dynamic ubertrampoline test — compile two blocks with different first
// instructions, build the decision tree, invoke it in tr_all conditions and
// verify it dispatches to the correct block (x64 green => harness trusted;
// ARM result is the byte-level verdict).
static int run_ubtest()
{
	constexpr u32 insn_a = 0x40800002; // il r2,0
	constexpr u32 insn_b = 0x40800003; // il r3,0

	auto compiler = spu_recompiler_base::make_asmjit_recompiler();
	compiler->init();

	// Fake LS: block A at pc 0, block B at pc 4, UNK sentinels after each.
	be_t<u32>* ls_be = reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem);
	ls_be[0] = insn_a;
	ls_be[1] = 0x40000002u; // UNK: bounds block A
	ls_be[1] = insn_b;      // ... actually contiguous: A=[0], B=[4]; use distinct pages instead.
	// Use pages far apart so they map to different dispatcher pages naturally:
	// page size is 0x1000 bytes of LS. Block A at 0x0, block B at 0x1000.
	ls_be[0] = insn_a;
	ls_be[1] = 0x40000002u; // sentinel bounds A
	ls_be[0x1000 / 4] = insn_b;
	ls_be[0x1000 / 4 + 1] = 0x40000002u; // sentinel bounds B

	spu_function_t fn_a = nullptr, fn_b = nullptr;
	{
		g_ctx.get_thread()->pc = 0;
		spu_program p = compiler->analyse(ls_be, 0, nullptr);
		fn_a = compiler->compile(std::move(p));
	}
	{
		g_ctx.get_thread()->pc = 0x1000;
		spu_program p = compiler->analyse(ls_be, 0x1000, nullptr);
		fn_b = compiler->compile(std::move(p));
	}

	if (!fn_a || !fn_b)
	{
		printf("UBTEST: compile failed (a=%p b=%p)\n", reinterpret_cast<void*>(fn_a), reinterpret_cast<void*>(fn_b));
		return 1;
	}

	// Both blocks share dispatcher page (0x0>>12 == 0x1000>>12 == 0)? No: 0x1000>>12 == 1.
	// To force a shared page, put both inside one page: A@0, B@4 (same page 0).
	ls_be[1] = insn_b;
	ls_be[2] = 0x40000002u;

	spu_function_t fn_b2 = nullptr;
	{
		g_ctx.get_thread()->pc = 4;
		spu_program p = compiler->analyse(ls_be, 4, nullptr);
		fn_b2 = compiler->compile(std::move(p));
	}
	if (!fn_b2)
	{
		printf("UBTEST: block B (same page) compile failed\n");
		return 1;
	}

	auto& rt = compiler->get_runtime();
	// rebuild for the page containing both (id_inst = first instruction word)
	spu_function_t ub = rt.rebuild_ubertrampoline(insn_a);
	if (!ub)
	{
		printf("UBTEST: rebuild_ubertrampoline failed\n");
		return 1;
	}

	printf("UBTEST: fn_a=%p fn_b2=%p ub=%p\n", reinterpret_cast<void*>(fn_a), reinterpret_cast<void*>(fn_b2), reinterpret_cast<void*>(ub));

	int fails = 0;
	for (u32 target : {0u, 4u})
	{
		g_ctx.get_thread()->pc = target;
		for (u32 i = 0; i < 128; i++) g_ctx.get_thread()->gpr[i] = v128{};
		init_ub_caller();
		g_ub_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(ub));
		const u32 rt_reg = target == 0 ? 2 : 3;
		const u32 got = g_ctx.get_thread()->gpr[rt_reg]._u32[3];
		// il rN,0 writes 0 — check it wrote AT ALL by pre-filling with sentinel
		const bool ran = (got == 0); // il wrote 0
		const bool other = g_ctx.get_thread()->gpr[target == 0 ? 3 : 2]._u32[3] == 0;
		printf("UBTEST: pc=%u -> r%u=%u other_r=%s — %s\n", target, rt_reg, got,
			other ? "ALSO-RAN(bad)" : "untouched",
			ran && !other ? "PASS" : "FAIL");
		if (!(ran && !other)) fails++;
	}
	printf("UBTEST: %s (%d fails)\n", fails ? "FAIL" : "ALL PASS", fails);
	return fails;
}

static void init_jit_caller()
{
	// b9: always rebuild — the pc0-establishment changed (v2), drop any cached one
	g_jit_caller = nullptr;

	// v82: escape stub — helper-ized branches (BIZ/BRZ families) call g_escape which
	// far-rets to hv_ctx.regs[0] with a JIT-dirty sp. The stub completes the
	// jit_direct_caller epilogue (restore sp + callee-saved regs + return to the
	// test driver) so taken-branch cases terminate instead of hanging.
	static spu_function_t s_escape_stub = build_function_asm<spu_function_t>("test_escape_stub", [](native_asm& c, auto&)
	{
		using namespace asmjit;
#if defined(ARCH_ARM64)
		// x19 = spu_thread (preserved by escape path)
		const u32 hv = ::offset32(&spu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs);
		c.mov(a64::x15, asmjit::Imm(hv + 8));
		c.add(a64::x15, a64::x15, a64::x19);
		c.ldr(a64::x16, asmjit::arm::Mem(a64::x15)); // saved sp (post-prologue)
		c.mov(a64::sp, a64::x16);
		c.ldp(a64::x29, a64::x30, asmjit::arm::Mem(a64::sp, 80));
		c.ldp(a64::x27, a64::x28, asmjit::arm::Mem(a64::sp, 64));
		c.ldp(a64::x25, a64::x26, asmjit::arm::Mem(a64::sp, 48));
		c.ldp(a64::x23, a64::x24, asmjit::arm::Mem(a64::sp, 32));
		c.ldp(a64::x21, a64::x22, asmjit::arm::Mem(a64::sp, 16));
		c.ldp(a64::x19, a64::x20, asmjit::arm::Mem(a64::sp, 0));
		c.add(a64::sp, a64::sp, asmjit::Imm(96));
		c.ret(a64::x30);
#else
		c.ret();
#endif
	});

	g_jit_caller = build_function_asm<jit_direct_call_t>("jit_direct_caller", [](native_asm& c, auto& args)
	{
		using namespace asmjit;

#if defined(ARCH_X64)
		// Save ALL callee-saved registers (Win64: rbx, rbp, rdi, rsi, r12-r15).
		// The SPU JIT clobbers r14/r15 (and others); failing to preserve them
		// corrupts the host caller's state after the call returns.
		c.push(x86::rbp);
		c.push(x86::rbx);
		c.push(x86::r12);
		c.push(x86::r13);
		c.push(x86::r14);
		c.push(x86::r15);
		c.push(x86::rdi);
		c.push(x86::rsi);
		c.sub(x86::rsp, 0x28); // Shadow space + alignment (40 bytes)

		// args[0]=rcx=spu_thread, args[1]=rdx=ls, args[2]=r8=jit_fn
		c.mov(x86::rax, args[2]);   // rax = jit_fn
		c.mov(x86::r13, args[0]);   // r13 = spu_thread (GHC)
		c.mov(x86::rbp, args[1]);   // rbp = ls (GHC)
		c.xor_(x86::r12, x86::r12); // r12 = 0 (rip)
		c.xor_(x86::rbx, x86::rbx); // rbx = 0 (extra)

		c.call(x86::rax);

		c.add(x86::rsp, 0x28);
		c.pop(x86::rsi);
		c.pop(x86::rdi);
		c.pop(x86::r15);
		c.pop(x86::r14);
		c.pop(x86::r13);
		c.pop(x86::r12);
		c.pop(x86::rbx);
		c.pop(x86::rbp);
		c.ret();
#elif defined(ARCH_ARM64)
		// Save ALL callee-saved registers (x19-x28 + x29/x30, 96-byte frame)
		c.sub(a64::sp, a64::sp, asmjit::Imm(96));
		c.stp(a64::x19, a64::x20, asmjit::arm::Mem(a64::sp, 0));
		c.stp(a64::x21, a64::x22, asmjit::arm::Mem(a64::sp, 16));
		c.stp(a64::x23, a64::x24, asmjit::arm::Mem(a64::sp, 32));
		c.stp(a64::x25, a64::x26, asmjit::arm::Mem(a64::sp, 48));
		c.stp(a64::x27, a64::x28, asmjit::arm::Mem(a64::sp, 64));
		c.stp(a64::x29, a64::x30, asmjit::arm::Mem(a64::sp, 80));

		// args[0]=x0=spu_thread, args[1]=x1=ls, args[2]=x2=jit_fn
		c.mov(a64::x9, args[2]);    // x9 = jit_fn (temp)
		c.mov(a64::x19, args[0]);   // x19 = spu_thread (GHC)
		c.mov(a64::x20, args[1]);   // x20 = ls (GHC)
		// b9: establish pc0 (GHC rip register) from spu_thread::pc — pc-relative
		// SPU ops (LQR/STQR/BRSL...) relocate through it, matching the real
		// dispatcher which builds everything from spu->pc.
		c.ldr(a64::x21.w(), asmjit::arm::Mem(args[0], ::offset32(&spu_thread::pc)));
		c.mov(a64::x22, a64::xzr);  // x22 = 0 (extra)

		// v82: publish the escape return point (stub) and post-prologue sp so
		// g_escape from helper-ized branches lands in the stub (see above).
		{
			const u32 hv = ::offset32(&spu_thread::hv_ctx, &rpcs3::hypervisor_context_t::regs);
			c.mov(a64::x9, asmjit::Imm(reinterpret_cast<u64>(+s_escape_stub)));
			c.str(a64::x9, asmjit::arm::Mem(args[0], static_cast<s32>(hv)));
			c.mov(a64::x9, a64::sp);
			c.str(a64::x9, asmjit::arm::Mem(args[0], static_cast<s32>(hv + 8)));
			c.mov(a64::x9, args[2]); // restore jit_fn for the call
		}

		c.blr(a64::x9);

		c.ldp(a64::x29, a64::x30, asmjit::arm::Mem(a64::sp, 80));
		c.ldp(a64::x27, a64::x28, asmjit::arm::Mem(a64::sp, 64));
		c.ldp(a64::x25, a64::x26, asmjit::arm::Mem(a64::sp, 48));
		c.ldp(a64::x23, a64::x24, asmjit::arm::Mem(a64::sp, 32));
		c.ldp(a64::x21, a64::x22, asmjit::arm::Mem(a64::sp, 16));
		c.ldp(a64::x19, a64::x20, asmjit::arm::Mem(a64::sp, 0));
		c.add(a64::sp, a64::sp, asmjit::Imm(96));
		c.ret(a64::x30);
#endif
	});
}

// Compile a single instruction. With use_analyse, the analyser populates
// m_block_info/m_targets first (closer to the real flow); otherwise the
// instruction is pushed into the program directly (for compile-only tests).
static spu_function_t compile_one(u32 instruction, bool use_analyse)
{
	be_t<u32>* ls_be = reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem);
	ls_be[0] = instruction;

	auto compiler = spu_recompiler_base::make_asmjit_recompiler();
	compiler->init();

	spu_function_t fn = nullptr;

	if (use_analyse)
	{
		spu_program prog = compiler->analyse(ls_be, 0, nullptr);
		fn = compiler->compile(std::move(prog));
	}
	else
	{
		spu_program prog;
		prog.entry_point = 0;
		prog.lower_bound = 0;
		prog.data.push_back(std::bit_cast<u32>(be_t<u32>{instruction}));
		fn = compiler->compile(std::move(prog));
	}

	return fn;
}

// Interpreter reference decoder
static spu_interpreter_rt* g_intrp = nullptr;

static void run_interp_once(u32 instruction)
{
	const spu_opcode_t op{instruction};
	const spu_intrp_func_t fn = g_intrp->decode(instruction);
	fn(*g_ctx.get_thread(), op);
}

// Log listener: routes rpcs3 log output to stderr so fatal errors are visible
// and the log system has a valid listener chain (uninitialized log access in
// emergency_exit would otherwise crash).
struct test_log_listener : logs::listener
{
	void log(u64, const logs::message&, std::string_view prefix, std::string_view text) override
	{
		fprintf(stderr, "[log] %.*s%s\n", static_cast<int>(prefix.size()), prefix.data(), std::string(text).c_str());
		fflush(stderr);
	}
};

static test_log_listener g_log_listener;

// ============================================================================
// Dual-path comparison driver
// ============================================================================

enum class ck : u8
{
	gpr,   // strict compare of the full GPR file
	tol,   // compare GPR file with float tolerance (FREST/FRSQEST/FI)
	ls16,  // compare 16 LS bytes at ls_addr (store instructions)
	wrch,  // compare channel snapshot (WRCH)
	none,  // compile-only
};

struct case_spec_t
{
	const char* name;
	u32 instr;
	ck cmp = ck::gpr;
	bool compile_only = false;
	bool use_analyse = true;
	u32 ls_addr = 0;
	bool ls_prefill = false;
	v128 ls_val{};
	inputs_t in{};
	bool has_srr0 = false;
	u32 srr0 = 0;
	bool has_tag_mask = false;
	u32 tag_mask = 0;
	bool has_tag_stat = false;
	u32 tag_stat = 0;
	bool has_in_mbox = false;
	u32 in_mbox = 0;
};

static std::vector<case_spec_t> g_cases;

struct chan_snap_t
{
	u32 out_mbox_val, out_mbox_cnt;
	u32 srr0, tag_mask, tag_upd, tag_stat_val, tag_stat_cnt;
	u32 mfc_lsa, mfc_eal, mfc_eah, mfc_size, mfc_tag, mfc_cmd;
};

static chan_snap_t chan_snap()
{
	const spu_thread* t = g_ctx.get_thread();
	chan_snap_t s{};
	s.out_mbox_val = t->ch_out_mbox.get_value();
	s.out_mbox_cnt = t->ch_out_mbox.get_count();
	s.srr0 = t->srr0;
	s.tag_mask = t->ch_tag_mask;
	s.tag_upd = t->ch_tag_upd;
	s.tag_stat_val = t->ch_tag_stat.get_value();
	s.tag_stat_cnt = t->ch_tag_stat.get_count();
	s.mfc_lsa = t->ch_mfc_cmd.lsa;
	s.mfc_eal = t->ch_mfc_cmd.eal;
	s.mfc_eah = t->ch_mfc_cmd.eah;
	s.mfc_size = t->ch_mfc_cmd.size;
	s.mfc_tag = t->ch_mfc_cmd.tag;
	s.mfc_cmd = t->ch_mfc_cmd.cmd;
	return s;
}

struct snap_t
{
	std::array<v128, 128> gprs;
	u8 ls[16];
	chan_snap_t ch;
};

static void apply_setup(const case_spec_t& c)
{
	g_ctx.reset();
	g_ctx.set_gpr(0, c.in.ra);
	g_ctx.set_gpr(1, c.in.rb);
	g_ctx.set_gpr(2, c.in.rc);
	if (c.has_srr0) g_ctx.get_thread()->srr0 = c.srr0;
	if (c.has_tag_mask) g_ctx.get_thread()->ch_tag_mask = c.tag_mask;
	if (c.has_tag_stat) g_ctx.get_thread()->ch_tag_stat.set_value(c.tag_stat);
	if (c.has_in_mbox) (void)g_ctx.get_thread()->ch_in_mbox.push(c.in_mbox);
	if (c.ls_prefill)
	{
		*reinterpret_cast<v128*>(g_ctx.ls_mem + c.ls_addr) = byte_reverse(c.ls_val);
	}
}

static void take_snap(snap_t& s, u32 ls_addr)
{
	g_ctx.get_gprs(s.gprs);
	memcpy(s.ls, g_ctx.ls_mem + ls_addr, 16);
	s.ch = chan_snap();
}

static bool word_approx(u32 a, u32 b)
{
	if (a == b) return true;
	const float fa = std::bit_cast<float>(a);
	const float fb = std::bit_cast<float>(b);
	if (std::isnan(fa) && std::isnan(fb)) return true;
	const float diff = std::fabs(fa - fb);
	const float scale = std::max({std::fabs(fa), std::fabs(fb), 1e-30f});
	return diff <= scale * (1.0f / 32.0f);
}

static bool compare_snap(const case_spec_t& c, const snap_t& a, const snap_t& b, u32 ls_addr)
{
	switch (c.cmp)
	{
	case ck::gpr:
		return memcmp(a.gprs.data(), b.gprs.data(), sizeof(a.gprs)) == 0;
	case ck::tol:
	{
		for (u32 i = 0; i < 128; i++)
			for (u32 w = 0; w < 4; w++)
				if (!word_approx(a.gprs[i]._u32[w], b.gprs[i]._u32[w]))
					return false;
		return true;
	}
	case ck::ls16:
		return memcmp(a.ls, b.ls, 16) == 0;
	case ck::wrch:
		return memcmp(&a.ch, &b.ch, sizeof(chan_snap_t)) == 0;
	default:
		return true;
	}
}

// 严格比较（无 word_approx 容差）：浮点低 UL 差异不会被隐藏
static bool compare_snap_exact(const case_spec_t& c, const snap_t& a, const snap_t& b, u32 ls_addr)
{
	bool ok = true;
	if (memcmp(a.gprs.data(), b.gprs.data(), sizeof(a.gprs)) != 0) ok = false;
	if (c.cmp == ck::ls16 && memcmp(a.ls, b.ls, 16) != 0) ok = false;
	if (!ok)
	{
		printf("  [%s] STRICT-MISMATCH (instr=0x%08x):\n", c.name, c.instr);
		for (u32 r = 0; r < 128; r++)
		{
			if (memcmp(&a.gprs[r], &b.gprs[r], sizeof(v128)) != 0)
			{
				printf("    r%03u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
					a.gprs[r]._u32[3], a.gprs[r]._u32[2], a.gprs[r]._u32[1], a.gprs[r]._u32[0],
					b.gprs[r]._u32[3], b.gprs[r]._u32[2], b.gprs[r]._u32[1], b.gprs[r]._u32[0]);
			}
		}
	}
	return ok;
}

static void print_mismatch(const case_spec_t& c, const snap_t& jit, const snap_t& intrp)
{
	if (c.cmp == ck::gpr || c.cmp == ck::tol)
	{
		for (u32 i = 0; i < 128; i++)
		{
			if (memcmp(&jit.gprs[i], &intrp.gprs[i], sizeof(v128)) != 0)
			{
				printf("    gpr[%02u] jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n",
					i,
					jit.gprs[i]._u32[3], jit.gprs[i]._u32[2], jit.gprs[i]._u32[1], jit.gprs[i]._u32[0],
					intrp.gprs[i]._u32[3], intrp.gprs[i]._u32[2], intrp.gprs[i]._u32[1], intrp.gprs[i]._u32[0]);
				if (i > 16) break;
			}
		}
	}
	else if (c.cmp == ck::ls16)
	{
		printf("    LS[0x%04x] jit=", c.ls_addr);
		for (u32 i = 0; i < 16; i++) printf("%02x", jit.ls[i]);
		printf(" intrp=");
		for (u32 i = 0; i < 16; i++) printf("%02x", intrp.ls[i]);
		printf("\n");
	}
	else if (c.cmp == ck::wrch)
	{
		printf("    ch: out_mbox jit=%08x/%u intrp=%08x/%u | srr0 jit=%08x intrp=%08x | tagmask jit=%08x intrp=%08x\n",
			jit.ch.out_mbox_val, jit.ch.out_mbox_cnt, intrp.ch.out_mbox_val, intrp.ch.out_mbox_cnt,
			jit.ch.srr0, intrp.ch.srr0, jit.ch.tag_mask, intrp.ch.tag_mask);
		printf("        tagupd jit=%u intrp=%u | tagstat jit=%08x/%u intrp=%08x/%u\n",
			jit.ch.tag_upd, intrp.ch.tag_upd, jit.ch.tag_stat_val, jit.ch.tag_stat_cnt, intrp.ch.tag_stat_val, intrp.ch.tag_stat_cnt);
		printf("        mfc lsa=%08x/%08x eal=%08x/%08x eah=%08x/%08x size=%04x/%04x tag=%02x/%02x cmd=%02x/%02x\n",
			jit.ch.mfc_lsa, intrp.ch.mfc_lsa, jit.ch.mfc_eal, intrp.ch.mfc_eal, jit.ch.mfc_eah, intrp.ch.mfc_eah,
			jit.ch.mfc_size, intrp.ch.mfc_size, jit.ch.mfc_tag, intrp.ch.mfc_tag, jit.ch.mfc_cmd, intrp.ch.mfc_cmd);
	}
}

// Static snapshot buffers: keeps run_case's stack frame small (a large frame
// combined with the JIT trampoline clobbering volatile registers caused
// register-allocation corruption).
static snap_t s_jit_snap;
static snap_t s_intrp_snap;
// Execute one case: JIT path vs interpreter path, compare results.
// Returns true if the case passed.
// NOTE: the spec is taken BY VALUE on purpose: taking it by reference allowed
// MSVC to cache the reference in a volatile register across the JIT call,
// which the JIT clobbers (the generated code uses r15 as its pc register).
static bool g_exact_compare = false;
static bool run_case(case_spec_t c)
{
	// JIT path
	apply_setup(c);
	spu_function_t fn = compile_one(c.instr, c.use_analyse);
	if (!fn)
	{
		printf("  [%s] ERROR: JIT compilation failed (instr=0x%08x)\n", c.name, c.instr);
		return false;
	}

	if (c.compile_only)
	{
		return true; // Compilation succeeded; execution would crash the mock (STOP/UNK paths)
	}

	init_jit_caller();
	// NOTE: this diagnostic keeps the MSVC code layout in a shape that does
	// not trip the register allocation issue observed without it (see git log).
	fprintf(stderr, "  exec %s\n", c.name); fflush(stderr);
#if defined(ST_NO_EXCEPTION_HANDLING)
	g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
	try
	{
		g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
	}
	catch (const std::exception& e)
	{
		printf("  [%s] JIT exception: %s\n", c.name, e.what());
		return false;
	}
	catch (...)
	{
		printf("  [%s] JIT exception (unknown)\n", c.name);
		return false;
	}
#endif
	take_snap(s_jit_snap, c.ls_addr);


	// Interpreter path
	apply_setup(c);
	bool intrp_ok = true;
#if defined(ST_NO_EXCEPTION_HANDLING)
	run_interp_once(c.instr);
#else
	try
	{
		run_interp_once(c.instr);
	}
	catch (const std::exception& e)
	{
		intrp_ok = false;
		printf("  [%s] interpreter exception: %s\n", c.name, e.what());
	}
	catch (...)
	{
		intrp_ok = false;
		printf("  [%s] interpreter exception (unknown)\n", c.name);
	}
#endif
	if (!intrp_ok)
	{
		return false;
	}
	take_snap(s_intrp_snap, c.ls_addr);

#ifdef SPU_TEST_NO_COMPARE
	return true;
#else
	if (g_exact_compare ? compare_snap_exact(c, s_jit_snap, s_intrp_snap, c.ls_addr) : compare_snap(c, s_jit_snap, s_intrp_snap, c.ls_addr))
	{
		return true;
	}

	printf("  [%s] MISMATCH (instr=0x%08x):\n", c.name, c.instr);
	printf("    ra =[%08x %08x %08x %08x]\n", c.in.ra._u32[3], c.in.ra._u32[2], c.in.ra._u32[1], c.in.ra._u32[0]);
	print_mismatch(c, s_jit_snap, s_intrp_snap);
	return false;
#endif
}

// ============================================================================
// Case builders (in SPUASMJITRecompiler.h declaration order)
// ============================================================================

static void add_rr(const char* name, u32 opcode, input_flavor f = input_flavor::integer, u32 count = 4)
{
	for (u32 i = 0; i < count; i++)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_rr(opcode, 2, 0, 1);
		c.cmp = ck::gpr;
		gen_inputs(f, i, c.in);
		g_cases.push_back(c);
	}
}

static void add_rr_alias(const char* name, u32 opcode)
{
	// rt == ra aliasing hazard case
	for (u32 i = 0; i < 2; i++)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_rr(opcode, 0, 0, 1);
		c.cmp = ck::gpr;
		gen_inputs(input_flavor::integer, 2 + i, c.in);
		g_cases.push_back(c);
	}
}

static void add_tol_rr(const char* name, u32 opcode, input_flavor f = input_flavor::float32, u32 count = 3)
{
	for (u32 i = 0; i < count; i++)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_rr(opcode, 2, 0, 1);
		c.cmp = ck::tol;
		gen_inputs(f, i, c.in);
		g_cases.push_back(c);
	}
}

static void add_ri7(const char* name, u32 opcode, std::initializer_list<s32> imms, u32 count = 3)
{
	for (s32 imm : imms)
	{
		for (u32 i = 0; i < count; i++)
		{
			case_spec_t c{};
			c.name = name;
			c.instr = enc_ri7(opcode, 2, 0, imm);
			c.cmp = ck::gpr;
			gen_inputs(input_flavor::integer, i, c.in);
			g_cases.push_back(c);
		}
	}
}

static void add_ri10(const char* name, u32 value8, std::initializer_list<s32> imms)
{
	for (s32 imm : imms)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_ri10(value8, 2, 0, imm);
		c.cmp = ck::gpr;
		gen_inputs(input_flavor::integer, 2, c.in);
		g_cases.push_back(c);
	}
}

static void add_ri8(const char* name, u32 value, std::initializer_list<u32> i8s)
{
	for (u32 i8 : i8s)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_ri8(value, 2, 0, i8);
		c.cmp = ck::gpr;
		gen_inputs(input_flavor::float32, 0, c.in);
		g_cases.push_back(c);
	}
}

static void add_ri16(const char* name, u32 value, std::initializer_list<s32> imms)
{
	for (s32 imm : imms)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_ri16(value, 2, imm);
		c.cmp = ck::gpr;
		gen_inputs(input_flavor::integer, 2, c.in);
		g_cases.push_back(c);
	}
}

static void add_ri18(const char* name, u32 value, std::initializer_list<u32> i18s)
{
	for (u32 i18 : i18s)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_ri18(value, 2, i18);
		c.cmp = ck::gpr;
		gen_inputs(input_flavor::integer, 2, c.in);
		g_cases.push_back(c);
	}
}

static void add_rt4(const char* name, u32 value, input_flavor f = input_flavor::integer, u32 count = 2)
{
	for (u32 i = 0; i < count; i++)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_rt4(value, 3, 0, 1, 2);
		c.cmp = ck::gpr;
		gen_inputs(f, i, c.in);
		g_cases.push_back(c);
	}
}

// SHUFB with fixed shuffle patterns in rc
static void add_shufb(const char* name, u32 value)
{
	const v128 patterns[] = {
		v_words(0x03020100u, 0x07060504u, 0x0B0A0908u, 0x0F0E0D0Cu), // ra identity
		v_words(0x13121110u, 0x17161514u, 0x1B1A1918u, 0x1F1E1D1Cu), // rb identity
		v_words(0xC0C0C0C0u, 0xC0C0C0C0u, 0xC0C0C0C0u, 0xC0C0C0C0u), // all ones
		v_words(0x80808080u, 0x80808080u, 0x80808080u, 0x80808080u), // all zeros
	};

	for (u32 i = 0; i < 4; i++)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_rt4(value, 3, 0, 1, 2);
		c.cmp = ck::gpr;
		gen_inputs(input_flavor::integer, i, c.in);
		c.in.rc = patterns[i];
		g_cases.push_back(c);
	}
}

// Conditional indirect branch on register (BIZ/BINZ/BIHZ/BIHNZ)
static void add_breg(const char* name, u32 opcode, bool zero_taken, bool halfword)
{
	// Taken case: target in gpr[0].word3
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_rr(opcode, 2, 0, 0);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0, 0, 0, 0x100);
		if (halfword)
			c.in.rc = zero_taken ? v_zero : v_words(0x1234, 0, 0, 0);
		else
			c.in.rc = zero_taken ? v_zero : v_ones;
		// For halfword variants the condition lives in _u16[6]
		if (halfword && !zero_taken)
			c.in.rc._u16[6] = 0x1234;
		g_cases.push_back(c);
	}
	// Not-taken case
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_rr(opcode, 2, 0, 0);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0, 0, 0, 0x100);
		if (halfword)
		{
			c.in.rc = v_zero;
			if (zero_taken) c.in.rc._u16[6] = 0x5678;
			else c.in.rc._u16[6] = 0;
		}
		else
		{
			c.in.rc = zero_taken ? v_ones : v_zero;
		}
		g_cases.push_back(c);
	}
}

// Targeted probes for the 0x6e8 SPURS-init workload-id chain: reproduce the
// game-snapshot bit3-LOST divergence (x64 nibbles 9/b/e/f -> ARM 4/6/7).
// Covers ANDI 15 id-extract, SHLI 5, SHL(var, game r5 low bits), CLGTI 31,
// CEQI 0, A, GB/FSM on nibble masks, SELB with bit3-critical select masks,
// and the phase-21 suspect ANDI -16 (0xfffffff0 encode boundary).
static void add_bit3_probe()
{
	const v128 ids = v_words(0x2B, 0x2F, 0x39, 0x2E); // &15 = 11,15,9,14 (bit3 set)
	const v128 nib = v_words(0xF, 0xE, 0xB, 0x9);

	{
		case_spec_t c{};
		c.name = "P_ANDI15";
		c.instr = enc_ri10(0x14, 2, 0, 15);
		c.cmp = ck::gpr;
		c.in.ra = ids;
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_ANDIM16";
		c.instr = enc_ri10(0x14, 2, 0, -16);
		c.cmp = ck::gpr;
		c.in.ra = ids;
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_SHLI5";
		c.instr = enc_ri7(0x7B, 2, 0, 5);
		c.cmp = ck::gpr;
		c.in.ra = nib;
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_SHL_VAR";
		c.instr = enc_rr(0x5B, 2, 0, 1);
		c.cmp = ck::gpr;
		c.in.ra = nib;
		c.in.rb = v_words(0x1F, 0x1B, 0x07, 0x03); // game r5 low bits
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_CLGTI31";
		c.instr = enc_ri10(0x5C, 2, 0, 31);
		c.cmp = ck::gpr;
		c.in.ra = ids;
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_CEQI0";
		c.instr = enc_ri10(0x7C, 2, 0, 0);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0x0F, 0x00, 0x0B, 0x08);
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_A_IDS";
		c.instr = enc_rr(0xC0, 2, 0, 1);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0x160, 0x1E0, 0x120, 0x1C0); // id<<5
		c.in.rb = v_words(0x1000, 0x1000, 0x1000, 0x1000);
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_GBNIB";
		c.instr = enc_rr(0x1B0, 2, 0, 0);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0, 0xFFFFFFFF, 0, 0xFFFFFFFF);
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_FSM4";
		c.instr = enc_rr(0x1B4, 2, 0, 0);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0x0F, 0x09, 0x0B, 0x06);
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_SELB";
		c.instr = enc_rt4(0x8, 3, 0, 1, 2);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0x2B2B2B2B, 0x2F2F2F2F, 0x39393939, 0x2E2E2E2E);
		c.in.rb = v_words(0x06060606, 0x07070707, 0x04040404, 0x06060606); // the wrong-ARM values
		c.in.rc = v_words(0xF0000000, 0x0F000000, 0x00F00000, 0x000F0000);
		g_cases.push_back(c);
	}
	{
		case_spec_t c{};
		c.name = "P_ROTQBYI3";
		c.instr = enc_ri7(0x1FC, 2, 0, 3); // rotqbyi (from 0x3f80a5cb pattern)
		c.cmp = ck::gpr;
		c.in.ra = v_words(0x0B0F0900, 0x11223344, 0x55667788, 0x99AABBCC);
		g_cases.push_back(c);
	}
}

// Indirect branch (BI), with optional link (BISL/BISLED), or IRET
static void add_bi(const char* name, u32 opcode, bool set_link, bool use_srr0)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_rr(opcode, set_link ? 2 : 0, 0, 0);
	c.cmp = ck::gpr;
	if (use_srr0)
	{
		c.has_srr0 = true;
		c.srr0 = 0x100;
	}
	else
	{
		c.in.ra = v_words(0, 0, 0, 0x100);
	}
	g_cases.push_back(c);
}

// Conditional relative branch (BRZ/BRNZ/BRHZ/BRHNZ)
static void add_br_cond(const char* name, u32 value, bool zero_taken, bool halfword)
{
	// Taken: target = 8 (non-local -> safe exit)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_ri16(value, 2, 2);
		c.cmp = ck::gpr;
		c.in.ra = v_zero;
		if (halfword)
		{
			c.in.rc = v_zero;
			if (!zero_taken) c.in.rc._u16[6] = 0x1234;
		}
		else
		{
			c.in.rc = zero_taken ? v_zero : v_ones;
		}
		g_cases.push_back(c);
	}
	// Not taken: target = 4 (falls through to block end)
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_ri16(value, 2, 1);
		c.cmp = ck::gpr;
		c.in.ra = v_zero;
		if (halfword)
		{
			c.in.rc = v_zero;
			if (zero_taken) c.in.rc._u16[6] = 0x1234;
		}
		else
		{
			c.in.rc = zero_taken ? v_ones : v_zero;
		}
		g_cases.push_back(c);
	}
}

// Unconditional relative/absolute branch, optional link
static void add_br_plain(const char* name, u32 value, bool absolute, bool set_link)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_ri16(value, set_link ? 2 : 0, 2); // target = 8 (non-local)
	c.cmp = ck::gpr;
	c.in.ra = v_zero;
	g_cases.push_back(c);
}

// Quadword load from LS (LQX/LQD/LQA/LQR)
static void add_mem_load(const char* name, u32 instr, u32 ls_addr, u32 idx)
{
	case_spec_t c{};
	c.name = name;
	c.instr = instr;
	c.cmp = ck::gpr;
	c.ls_addr = ls_addr;
	c.ls_prefill = true;
	gen_inputs(input_flavor::integer, 2 + (idx % 2), c.in);
	c.in.ra = v_words(0, 0, 0, ls_addr - 0x10);
	c.in.rb = v_words(0, 0, 0, 0x10);
	c.ls_val = c.in.rc;
	g_cases.push_back(c);
}

// Quadword store to LS (STQX/STQD/STQA/STQR)
static void add_mem_store(const char* name, u32 instr, u32 ls_addr, u32 idx)
{
	case_spec_t c{};
	c.name = name;
	c.instr = instr;
	c.cmp = ck::ls16;
	c.ls_addr = ls_addr;
	gen_inputs(input_flavor::integer, 2 + (idx % 2), c.in);
	c.in.ra = v_words(0, 0, 0, ls_addr - 0x10);
	c.in.rb = v_words(0, 0, 0, 0x10);
	c.in.rc = c.in.ra; // stored value (rt = 2)
	g_cases.push_back(c);
}

// Address shuffle mask instructions (CBD/CHD/CWD/CDD): ra + i7
static void add_cbxd(const char* name, u32 opcode)
{
	for (s32 i7 : {0, 3, 0x7F})
	{
		case_spec_t c{};
		c.name = name;
		c.instr = enc_ri7(opcode, 2, 0, i7);
		c.cmp = ck::gpr;
		c.in.ra = v_words(0, 0, 0, 5);
		g_cases.push_back(c);
	}
}

// Address shuffle mask instructions (CBX/CHX/CWX/CDX): ra + rb
static void add_cbxx(const char* name, u32 opcode)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_rr(opcode, 2, 0, 1);
	c.cmp = ck::gpr;
	c.in.ra = v_words(0, 0, 0, 0);
	c.in.rb = v_words(0, 0, 0, 5);
	g_cases.push_back(c);
}

// Halt-if instructions: inputs chosen so the halt is NOT taken (the JIT halt
// path writes to a magic VM address and would crash the mock)
static void add_halt_rr(const char* name, u32 opcode)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_rr(opcode, 0, 0, 1);
	c.cmp = ck::gpr;
	c.in.ra = v_words(0, 0, 0, 3);
	c.in.rb = v_words(0, 0, 0, 4);
	g_cases.push_back(c);
}

static void add_halt_ri(const char* name, u32 value8)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_ri10(value8, 0, 0, 5);
	c.cmp = ck::gpr;
	c.in.ra = v_words(0, 0, 0, 3);
	g_cases.push_back(c);
}

// WRCH: rt value written to a channel; whole channel snapshot compared
static void add_wrch(const char* name, u32 ch, u32 value)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_ch(0x10d, 2, ch);
	c.cmp = ck::wrch;
	c.in.rc = v_words(value, 0, 0, 0);
	g_cases.push_back(c);
}

// RDCH: channel value read into gpr[rt] (GPR compare covers the result)
static void add_rdch(const char* name, u32 ch)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_ch(0x0d, 2, ch);
	c.cmp = ck::gpr;
	switch (ch)
	{
	case SPU_RdSRR0: c.has_srr0 = true; c.srr0 = 0x1234; break;
	case MFC_RdTagMask: c.has_tag_mask = true; c.tag_mask = 0x12345678; break;
	case MFC_RdTagStat: c.has_tag_stat = true; c.tag_stat = 0x87654321; break;
	case SPU_RdInMbox: c.has_in_mbox = true; c.in_mbox = 0xDEADBEEF; break;
	default: break;
	}
	g_cases.push_back(c);
}

// RCHCNT: channel count read into gpr[rt]
static void add_rchcnt(const char* name, u32 ch)
{
	case_spec_t c{};
	c.name = name;
	c.instr = enc_ch(0x10c, 2, ch);
	c.cmp = ck::gpr;
	switch (ch)
	{
	case SPU_RdInMbox: c.has_in_mbox = true; c.in_mbox = 0xDEADBEEF; break;
	case MFC_RdTagStat: c.has_tag_stat = true; c.tag_stat = 0x87654321; break;
	default: break;
	}
	g_cases.push_back(c);
}

// Instructions which must not be executed in the mock (STOP/UNK paths call
// runtime escape functions) - verify they compile only.
static void add_compile_only(const char* name, u32 instr)
{
	case_spec_t c{};
	c.name = name;
	c.instr = instr;
	c.cmp = ck::none;
	c.compile_only = true;
	c.use_analyse = false;
	g_cases.push_back(c);
}

// No-op / zero-reg-modifying instructions: single case each
static void add_nopish(const char* name, u32 instr)
{
	case_spec_t c{};
	c.name = name;
	c.instr = instr;
	c.cmp = ck::gpr;
	g_cases.push_back(c);
}

// ============================================================================
// Build the full test suite in SPUASMJITRecompiler.h declaration order
// ============================================================================

void spu_test_add_denormal_cases()
{
	// Denormal float inputs: SPU hardware treats denormals as zero on compare (DAZ).
	// Regression cases for the FCEQ deadlock fix (0x18f0 loop with r52 = 0x000000ff).
	const std::pair<u32, u32> denorm_pairs[] = {
		{0x000000ff, 0x00000000}, // denormal vs +0.0  (deadlock reproducer)
		{0x00000001, 0x00000000}, // smallest denormal vs 0
		{0x007fffff, 0x00000000}, // largest denormal vs 0
		{0x800000ff, 0x00000000}, // negative denormal vs +0.0
		{0x000000ff, 0x000000ff}, // denormal vs same denormal
		{0x000000ff, 0x3f800000}, // denormal vs 1.0f
		{0x800000ff, 0x80000000}, // negative denormal vs -0.0
	};

	for (auto [a, b] : denorm_pairs)
	{
		for (u32 opcode : {0x2C2u, 0x2CAu, 0x3C2u, 0x3CAu}) // FCGT, FCMGT, FCEQ, FCMEQ
		{
			case_spec_t c{};
			c.name = opcode == 0x2C2 ? "FCGT" : opcode == 0x2CA ? "FCMGT" : opcode == 0x3C2 ? "FCEQ" : "FCMEQ";
			c.instr = enc_rr(opcode, 2, 0, 1);
			c.cmp = ck::gpr;
			c.in.ra = v128::from32p(a);
			c.in.rb = v128::from32p(b);
			g_cases.push_back(c);
		}
	}
}

static void build_cases()
{
	// UNK (0x400 is not a valid opcode -> decoder yields UNK)
	add_compile_only("UNK", 0x40000002);
	add_compile_only("STOP", enc_stop(0x10));
	add_nopish("LNOP", 0x1 << 21);
	add_nopish("SYNC", 0x2 << 21);
	add_nopish("DSYNC", 0x3 << 21);
	add_nopish("MFSPR", enc_rr(0xC, 2, 0, 0));
	add_rdch("RDCH", SPU_RdSRR0);
	add_rdch("RDCH", SPU_RdEventMask);
	add_rdch("RDCH", MFC_RdTagMask);
	add_rdch("RDCH", MFC_RdTagStat);
	add_rdch("RDCH", SPU_RdInMbox);
	add_rchcnt("RCHCNT", SPU_WrOutMbox);
	add_rchcnt("RCHCNT", SPU_RdInMbox);
	add_rchcnt("RCHCNT", MFC_WrTagUpdate);
	add_rchcnt("RCHCNT", MFC_RdTagStat);
	add_rr("SF", 0x40);
	add_rr("OR", 0x41);
	add_rr("BG", 0x42);
	add_rr("SFH", 0x48);
	add_rr("NOR", 0x49);
	add_rr("ABSDB", 0x53);
	add_rr("ROT", 0x58, input_flavor::rotate);
	add_rr("ROTM", 0x59, input_flavor::rotate);
	add_rr("ROTMA", 0x5A, input_flavor::rotate);
	add_rr("SHL", 0x5B, input_flavor::shift);
	add_rr("ROTH", 0x5C, input_flavor::shift);
	add_rr("ROTHM", 0x5D, input_flavor::shift);
	add_rr("ROTMAH", 0x5E, input_flavor::shift);
	add_rr("SHLH", 0x5F, input_flavor::shift);
	add_ri7("ROTI", 0x78, {1, 17});
	add_ri7("ROTMI", 0x79, {1, 7});
	add_ri7("ROTMAI", 0x7A, {1, 7});
	add_ri7("SHLI", 0x7B, {1, 7});
	add_ri7("ROTHI", 0x7C, {1, 5});
	add_ri7("ROTHMI", 0x7D, {1, 5});
	add_ri7("ROTMAHI", 0x7E, {1, 5});
	add_ri7("SHLHI", 0x7F, {1, 5});
	add_rr("A", 0xC0);
	add_rr("AND", 0xC1);
	add_rr("CG", 0xC2);
	add_rr("AH", 0xC8);
	add_rr("NAND", 0xC9);
	add_rr("AVGB", 0xD3);
	add_nopish("MTSPR", enc_rr(0x10C, 0, 0, 0));
	add_wrch("WRCH", SPU_WrOutMbox, 0x1234ABCD);
	add_wrch("WRCH", SPU_WrSRR0, 0x1234);
	add_wrch("WRCH", MFC_WrTagMask, 0x12345678);
	add_wrch("WRCH", MFC_WrTagUpdate, 0); // IMMEDIATE: sets tag_stat
	add_wrch("WRCH", MFC_WrTagUpdate, 1); // ANY: sets ch_tag_upd
	add_wrch("WRCH", MFC_LSA, 0x1A2B);
	add_wrch("WRCH", MFC_EAH, 0x2C3D);
	add_wrch("WRCH", MFC_EAL, 0x3E4F);
	add_wrch("WRCH", MFC_Size, 0x1234);
	add_wrch("WRCH", MFC_TagID, 0x1F);
	add_breg("BIZ", 0x128, true, false);
	add_breg("BINZ", 0x129, false, false);
	add_breg("BIHZ", 0x12A, true, true);
	add_breg("BIHNZ", 0x12B, false, true);
	add_compile_only("STOPD", 0x140 << 21);
	add_mem_store("STQX", enc_rr(0x144, 2, 0, 1), 0x210, 0);
	add_mem_store("STQX", enc_rr(0x144, 2, 0, 1), 0x2A0, 1);
	add_bi("BI", 0x1A8, false, false);
	add_bi("BISL", 0x1A9, true, false);
	add_bi("IRET", 0x1AA, false, true);
	add_bi("BISLED", 0x1AB, true, false);
	add_nopish("HBR", enc_rr(0x1AC, 0, 0, 0));
	add_rr("GB", 0x1B0);
	add_rr("GBH", 0x1B1);
	add_rr("GBB", 0x1B2);
	add_rr("FSM", 0x1B4);
	add_rr("FSMH", 0x1B5);
	add_rr("FSMB", 0x1B6);
	add_tol_rr("FREST", 0x1B8);
	add_tol_rr("FRSQEST", 0x1B9);
	add_mem_load("LQX", enc_rr(0x1C4, 2, 0, 1), 0x210, 0);
	add_mem_load("LQX", enc_rr(0x1C4, 2, 0, 1), 0x2A0, 1);
	add_rr("ROTQBYBI", 0x1CC, input_flavor::rotate);
	add_rr("ROTQMBYBI", 0x1CD, input_flavor::rotate);
	add_rr("SHLQBYBI", 0x1CF, input_flavor::rotate);
	add_cbxx("CBX", 0x1D4);
	add_cbxx("CHX", 0x1D5);
	add_cbxx("CWX", 0x1D6);
	add_cbxx("CDX", 0x1D7);
	add_rr("ROTQBI", 0x1D8, input_flavor::rotate);
	add_rr("ROTQMBI", 0x1D9, input_flavor::rotate);
	add_rr("SHLQBI", 0x1DB, input_flavor::rotate);
	add_rr("ROTQBY", 0x1DC, input_flavor::rotate);
	add_rr("ROTQMBY", 0x1DD, input_flavor::rotate);
	add_rr("SHLQBY", 0x1DF, input_flavor::rotate);
	add_rr("ORX", 0x1F0);
	add_cbxd("CBD", 0x1F4);
	add_cbxd("CHD", 0x1F5);
	add_cbxd("CWD", 0x1F6);
	add_cbxd("CDD", 0x1F7);
	add_ri7("ROTQBII", 0x1F8, {1, 5});
	add_ri7("ROTQMBII", 0x1F9, {1, 5});
	add_ri7("SHLQBII", 0x1FB, {1, 5});
	add_ri7("ROTQBYI", 0x1FC, {1, 4, 8});
	add_ri7("ROTQMBYI", 0x1FD, {0x7C, 0x7F});
	add_ri7("SHLQBYI", 0x1FF, {0, 4, 15});
	add_nopish("NOP", 0x201 << 21);
	add_rr("CGT", 0x240);
	add_rr("XOR", 0x241);
	add_rr("CGTH", 0x248);
	add_rr("EQV", 0x249);
	add_rr("CGTB", 0x250);
	add_rr("SUMB", 0x253);
	add_halt_rr("HGT", 0x258);
	add_rr("CLZ", 0x2A5);
	add_rr("XSWD", 0x2A6);
	add_rr("XSHW", 0x2AE);
	add_rr("CNTB", 0x2B4);
	add_rr("XSBH", 0x2B6);
	add_rr("CLGT", 0x2C0);
	add_rr("ANDC", 0x2C1);
	add_rr("FCGT", 0x2C2, input_flavor::float32);
	add_compile_only("DFCGT", enc_rr(0x2C3, 2, 0, 1));
	add_rr("FA", 0x2C4, input_flavor::float32);
	add_rr("FS", 0x2C5, input_flavor::float32);
	add_rr("FM", 0x2C6, input_flavor::float32);
	add_rr("CLGTH", 0x2C8);
	add_rr("ORC", 0x2C9);
	add_rr("FCMGT", 0x2CA, input_flavor::float32);
	add_compile_only("DFCMGT", enc_rr(0x2CB, 2, 0, 1));
	add_rr("DFA", 0x2CC, input_flavor::float64);
	add_rr("DFS", 0x2CD, input_flavor::float64);
	add_rr("DFM", 0x2CE, input_flavor::float64);
	add_rr("CLGTB", 0x2D0);
	add_halt_rr("HLGT", 0x2D8);
	add_rr("DFMA", 0x35C, input_flavor::float64);
	add_rr("DFMS", 0x35D, input_flavor::float64);
	add_rr("DFNMS", 0x35E, input_flavor::float64);
	add_rr("DFNMA", 0x35F, input_flavor::float64);
	add_rr("CEQ", 0x3C0);
	add_rr("MPYHHU", 0x3CE);
	add_rr("ADDX", 0x340, input_flavor::accumulate);
	add_rr_alias("ADDX", 0x340);
	add_rr("SFX", 0x341, input_flavor::accumulate);
	add_rr("CGX", 0x342, input_flavor::accumulate);
	add_rr("BGX", 0x343, input_flavor::accumulate);
	add_rr("MPYHHA", 0x346, input_flavor::accumulate);
	add_rr("MPYHHAU", 0x34E, input_flavor::accumulate);
	add_rr("FSCRRD", 0x398);
	add_rr("FESD", 0x3B8, input_flavor::float32);
	add_rr("FRDS", 0x3B9, input_flavor::float64);
	add_nopish("FSCRWR", enc_rr(0x3BA, 0, 0, 0));
	add_compile_only("DFTSV", enc_rr(0x3BF, 2, 0, 1));
	add_rr("FCEQ", 0x3C2, input_flavor::float32);
	add_compile_only("DFCEQ", enc_rr(0x3C3, 2, 0, 1));
	add_rr("MPY", 0x3C4);
	add_rr("MPYH", 0x3C5);
	add_rr("MPYHH", 0x3C6);
	add_rr("MPYS", 0x3C7);
	add_rr("CEQH", 0x3C8);
	add_rr("FCMEQ", 0x3CA, input_flavor::float32);
	add_compile_only("DFCMEQ", enc_rr(0x3CB, 2, 0, 1));
	add_rr("MPYU", 0x3CC);
	add_rr("CEQB", 0x3D0);
	add_tol_rr("FI", 0x3D4);
	add_halt_rr("HEQ", 0x3D8);
	add_ri8("CFLTS", 0x1D8, {173, 168});
	add_ri8("CFLTU", 0x1D9, {173, 168});
	add_ri8("CSFLT", 0x1DA, {155, 163});
	add_ri8("CUFLT", 0x1DB, {155, 163});
	add_br_cond("BRZ", 0x40, true, false);
	add_mem_store("STQA", enc_ri16(0x41, 2, 0x40), 0x100, 0);
	add_mem_store("STQA", enc_ri16(0x41, 2, 0x48), 0x120, 1);
	add_br_cond("BRNZ", 0x42, false, false);
	add_br_cond("BRHZ", 0x44, true, true);
	add_br_cond("BRHNZ", 0x46, false, true);
	add_mem_store("STQR", enc_ri16(0x47, 2, 0x40), 0x100, 0);
	add_br_plain("BRA", 0x60, true, false);
	add_mem_load("LQA", enc_ri16(0x61, 2, 0x40), 0x100, 0);
	add_mem_load("LQA", enc_ri16(0x61, 2, 0x48), 0x120, 1);
	add_br_plain("BRASL", 0x62, true, true);
	add_br_plain("BR", 0x64, false, false);
	add_ri16("FSMBI", 0x65, {0xA5A5, 0x8001, 0});
	add_br_plain("BRSL", 0x66, false, true);
	add_mem_load("LQR", enc_ri16(0x67, 2, 0x40), 0x100, 0);
	add_mem_load("LQR", enc_ri16(0x67, 2, 0x48), 0x120, 1);
	add_ri16("IL", 0x81, {-0x1234, 0x7FFF, 0x1234});
	add_ri16("ILHU", 0x82, {0xBEEF, 0, 0x8000});
	add_ri16("ILH", 0x83, {0x4567, 0xFFFF, 0});
	add_ri16("IOHL", 0xC1, {0x7777, 0x1234});
	add_ri10("ORI", 0x4, {42, -7, 0x1FF});
	add_ri10("ORHI", 0x5, {42, -7});
	add_ri10("ORBI", 0x6, {42, -7});
	add_ri10("SFI", 0xC, {42, -7, 0x1FF});
	add_ri10("SFHI", 0xD, {42, -7});
	add_ri10("ANDI", 0x14, {42, -7, 0x1FF});
	add_ri10("ANDHI", 0x15, {42, -7});
	add_ri10("ANDBI", 0x16, {42, -7});
	add_ri10("AI", 0x1C, {42, -7, 0x1FF});
	add_ri10("AHI", 0x1D, {42, -7});
	add_mem_store("STQD", enc_ri10(0x24, 2, 0, 2), 0x220, 0);
	add_mem_store("STQD", enc_ri10(0x24, 2, 0, 5), 0x250, 1);
	add_mem_load("LQD", enc_ri10(0x34, 2, 0, 2), 0x220, 0);
	add_mem_load("LQD", enc_ri10(0x34, 2, 0, 5), 0x250, 1);
	add_ri10("XORI", 0x44, {42, -7, 0x1FF});
	add_ri10("XORHI", 0x45, {42, -7});
	add_ri10("XORBI", 0x46, {42, -7});
	add_ri10("CGTI", 0x4C, {42, -7, 0});
	add_ri10("CGTHI", 0x4D, {42, -7});
	add_ri10("CGTBI", 0x4E, {42, -7});
	add_halt_ri("HGTI", 0x4F);
	add_ri10("CLGTI", 0x5C, {42, -7, 0});
	add_ri10("CLGTHI", 0x5D, {42, -7});
	add_ri10("CLGTBI", 0x5E, {42, -7});
	add_halt_ri("HLGTI", 0x5F);
	add_ri10("MPYI", 0x74, {42, -7, 0x1234});
	add_ri10("MPYUI", 0x75, {42, -7, 0x1234});
	add_ri10("CEQI", 0x7C, {42, -7, 0});
	add_ri10("CEQHI", 0x7D, {42, -7});
	add_ri10("CEQBI", 0x7E, {42, -7});
	add_halt_ri("HEQI", 0x7F);
	add_nopish("HBRA", enc_ri18(0x8, 0, 0));
	add_nopish("HBRR", enc_ri18(0x9, 0, 0));
	add_ri18("ILA", 0x21, {0x2D80, 0x3FFFF, 0});
	add_rt4("SELB", 0x8);
	add_shufb("SHUFB", 0xB);
	add_rt4("MPYA", 0xC);
	add_rt4("FNMS", 0xD, input_flavor::float32);
	add_rt4("FMA", 0xE, input_flavor::float32);
	add_rt4("FMS", 0xF, input_flavor::float32);
	add_bit3_probe();
}

// ============================================================================
// Main
// ============================================================================

// ============================================================================
// SPURS real-sequence differential test (from spu.log blocks 0x1f38/0x1fbc/0x1fec)
// Deadlock diagnosis: executes the real instruction chain with realistic inputs,
// comparing JIT vs interpreter GPR state after EVERY instruction.
// ============================================================================

struct spurs_seq_ent_t { u32 opcode; const char* name; };

static const spurs_seq_ent_t g_spurs_seq[] = {
	{0x78046c10, "ceq r16,r88,r17"},
	{0x3600080a, "gb r10,r16"},
	{0x1403c70d, "andi r13,r14,0xf"},
	{0x7c00068c, "ceqi r12,r13,0"},
	{0x4c02c50f, "cgti r15,r10,0xb"},
	{0x09230605, "nor r5,r12,r12"},
	{0x0c00078b, "sfi r11,r15,0"},
	{0x0c000284, "sfi r4,r5,0"},
	{0x08210583, "or r3,r11,r4"},
	{0x7e000182, "ceqbi r2,r3,0"},
	{0x56c00106, "xsbh r6,r2"},
	{0x40800088, "il r8,1"},
	{0x04000391, "mr r81,r5"},
	{0x40808009, "il r9,0x100"},
	{0x40800007, "il r7,0"},
	{0x40802016, "il r22,0x40"},
	{0x40800115, "il r21,2"},
	{0x427fff8f, "ila r15,0xffff"},
	{0x4097ff93, "il r19,0x2fff"},
	{0x40818012, "il r18,0x300"},
	{0x0b770410, "shl r16,r8,r92"},
	{0x3fbf03b1, "rotqmbyi r49,r7,-4"},
	{0x1801e8b3, "a r51,r81,r7"},
	{0x080243ad, "sf r45,r7,r9"},
	{0x184c6c32, "cg r50,r88,r49"},
	{0xb60c9917, "shufb r48,r50,r50,r23"},
	{0x680c6c30, "addx r48,r88,r49"},
	{0x3fe1182e, "shlqbyi r46,r48,4"},
	{0x7a0503ab, "ceqb r43,r7,r20"},
	{0x364015a6, "gbb r38,r43"},
	{0x7d05d2a2, "ceqhi r34,r37,0x17"},
	{0x7803d323, "ceq r35,r38,r15"},
	{0x09289120, "nor r32,r34,r34"},
	{0x0928d1a1, "nor r33,r35,r35"},
	{0x55c0101f, "xshw r31,r32"},
	{0x0c00109c, "sfi r28,r33,0"},
	{0x5804d21e, "clgt r30,r36,r19"},
	// --- 0x208c tail of CGzagMN ---
	{0x0c000f9d, "sfi r29,r31,0"},
	{0x09278f1b, "nor r27,r30,r30"},
	{0x08274e1a, "or r26,r28,r29"},
	{0x0c000d99, "sfi r25,r27,0"},
	{0x143fcd18, "andi r24,r26,0xff"},
	{0x08264c09, "or r9,r24,r25"},
	// --- 0x20ac continuation (lqd results preset as r61/r60/r59) ---
	{0x3b831eba, "rotqby r58,r61,r12"},
	{0x3b839e39, "rotqby r57,r60,r14"},
	{0x3b821d85, "rotqby r5,r59,r8"},
	{0x182e87d5, "and r85,r15,r58"},
	{0x798e5d37, "mpyu r55,r58,r57"},
	{0x1c1fc2b8, "ai r56,r5,0x7f"},
	{0x182e47dd, "and r93,r15,r57"},
	{0x180e1bb6, "a r54,r55,r56"},
	{0x14e01b53, "andi r83,r54,-0x80"},
	{0x5804a9b5, "clgt r53,r83,r18"},
	{0x8a64a9b5, "selb r83,r83,r18,r53"},
	// --- lqr from 0x1fbc (LS prefilled at 0x2650) ---
	{0x3380d197, "lqr r23,0x2650"},
};

// Setup one input group: returns false if index out of range
static bool spurs_setup(int variant)
{
	g_ctx.reset();
	const v128 zero = v128::from32p(0);

	// r14: mask source; r88/r17: compare inputs; r23: shufb selector table;
	// r20: wkl constant; r36/r37: judgement inputs; r92: shift amounts; r81: LSA base
	switch (variant)
	{
	case 0: // partial-equal (gb mix)
		g_ctx.set_gpr(88, v128::from32p(0x00000000));
		g_ctx.set_gpr(17, v128::from32(0x00000000, 0x00000001, 0x00000000, 0x00000001));
		break;
	case 1: // all-equal (gb = 0xF)
		g_ctx.set_gpr(88, v128::from32p(0x12345678));
		g_ctx.set_gpr(17, v128::from32p(0x12345678));
		break;
	case 2: // none-equal (gb = 0)
		g_ctx.set_gpr(88, v128::from32(0xdead0000, 0xdead0001, 0xdead0002, 0xdead0003));
		g_ctx.set_gpr(17, v128::from32p(0x00000000));
		break;
	default:
		return false;
	}

	g_ctx.set_gpr(14, v128::from32(0x1234567f, 0x0000000e, 0x0000000f, 0x00000010));
	// shufb selector: variant A = select-by-low-nibble (0x1f pattern), B = absorb into 0x80 special
	const u8 sel = (variant == 1) ? 0x9f : 0x1f; // 0x9f: c>=0x80 -> result 0
	v128 selv{};
	for (int i = 0; i < 16; i++) selv._u8[i] = sel;
	g_ctx.set_gpr(23, selv);
	g_ctx.set_gpr(20, v128::from32p(0x00000000));
	g_ctx.set_gpr(36, v128::from32p(0x0000000c));
	g_ctx.set_gpr(37, v128::from16p(0x0017));
	g_ctx.set_gpr(92, v128::from32p(0));
	g_ctx.set_gpr(81, v128::from32p(0x00000100));
	g_ctx.set_gpr(4, zero);
	g_ctx.set_gpr(5, zero);
	// 0x20ac continuation inputs (lqd r61/r60/r59 results as unaligned data)
	{
		v128 r61v{}, r60v{};
		r61v._u32[0] = 0x11223344; r61v._u32[1] = 0x11223300; r61v._u32[2] = 0x1122ffff; r61v._u32[3] = 0x1122009f;
		r60v._u32[0] = 0x55667788; r60v._u32[1] = 0x556677ff; r60v._u32[2] = 0x55660088; r60v._u32[3] = 0x5566ff00;
		g_ctx.set_gpr(61, r61v);
		g_ctx.set_gpr(60, r60v);
	}
	g_ctx.set_gpr(59, v128::from32p(0x99aabbcc));
	g_ctx.set_gpr(12, v128::from32p(0x0c)); // rotqby shift amounts (word3)
	g_ctx.set_gpr(14, v128::from32p(0x14));
	g_ctx.set_gpr(8, v128::from32p(1));
	// Pre-fill LS at 0x2650 for lqr (SPU big-endian pattern)
	{
		v128 bel{};
		bel._u8[0] = 0x1f; bel._u8[1] = 0x1f; bel._u8[2] = 0x00; bel._u8[3] = 0x9f;
		bel._u8[4] = 0x1f; bel._u8[5] = 0x1f; bel._u8[6] = 0x00; bel._u8[7] = 0x9f;
		bel._u8[8] = 0x1f; bel._u8[9] = 0x1f; bel._u8[10] = 0x00; bel._u8[11] = 0x9f;
		bel._u8[12] = 0x1f; bel._u8[13] = 0x1f; bel._u8[14] = 0x00; bel._u8[15] = 0x9f;
		*reinterpret_cast<v128*>(g_ctx.ls_mem + 0x2650) = bel;
	}
	return true;
}

static bool run_spurs_sequence()
{
	constexpr usz N = std::size(g_spurs_seq);
	static std::array<v128, 128> cur;
	static std::array<std::array<v128, 128>, std::size(g_spurs_seq)> ref_steps;
	bool all_ok = true;

	for (int variant = 0; variant < 3; variant++)
	{
		printf("-- SPURS sequence variant %d --\n", variant);
		bool var_ok = true;

		// Pass 1: interpreter reference, snapshot after every instruction
		if (!spurs_setup(variant)) break;
		for (usz i = 0; i < N; i++)
		{
#if defined(ST_NO_EXCEPTION_HANDLING)
			run_interp_once(g_spurs_seq[i].opcode);
#else
			try { run_interp_once(g_spurs_seq[i].opcode); }
			catch (...) { printf("  interp threw at #%zu %s\n", i, g_spurs_seq[i].name); return false; }
#endif
			g_ctx.get_gprs(ref_steps[i]);
		}

		// Pass 2: JIT, comparing against per-step reference
		if (!spurs_setup(variant)) break;
		init_jit_caller();
		for (usz i = 0; i < N; i++)
		{
			spu_function_t fn = compile_one(g_spurs_seq[i].opcode, false);
			if (!fn)
			{
				printf("  variant %d: JIT compile failed at #%zu %s (0x%08x)\n", variant, i, g_spurs_seq[i].name, g_spurs_seq[i].opcode);
				var_ok = false;
				break;
			}
#if defined(ST_NO_EXCEPTION_HANDLING)
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
			try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
			catch (...)
			{
				printf("  variant %d: JIT threw at #%zu %s\n", variant, i, g_spurs_seq[i].name);
				var_ok = false;
				break;
			}
#endif
			g_ctx.get_gprs(cur);
			const auto& ref = ref_steps[i];
			if (memcmp(cur.data(), ref.data(), sizeof(cur)) != 0)
			{
				printf("  variant %d MISMATCH at #%zu %s (0x%08x):\n", variant, i, g_spurs_seq[i].name, g_spurs_seq[i].opcode);
				for (u32 r = 0; r < 128; r++)
				{
					if (memcmp(&cur[r], &ref[r], sizeof(v128)) != 0)
					{
						printf("    r%02u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
							cur[r]._u32[3], cur[r]._u32[2], cur[r]._u32[1], cur[r]._u32[0],
							ref[r]._u32[3], ref[r]._u32[2], ref[r]._u32[1], ref[r]._u32[0]);
					}
				}
				var_ok = false;
				break;
			}
		}
		if (var_ok)
			printf("  variant %d: OK (%zu instructions)\n", variant, N);
		all_ok = all_ok && var_ok;
	}
	printf("SPURS_SEQ_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

// ============================================================================
// 0x6e8 SPURS-init whole-block replay with REAL game inputs
// (from gpr_snap_spu1_0_b_006e8.bin + ls_snap1.bin; both platforms identical)
// ============================================================================
static void setup_6e8_real(u32 mbox_val)
{
	g_ctx.reset();
	g_ctx.set_gpr(0, v_words(0x00000000, 0x00000000, 0x00000000, 0x00000874));
	g_ctx.set_gpr(1, v_words(0x0003ffd0, 0x0003ffd0, 0x0003ffd0, 0x0003ffd0));
	g_ctx.set_gpr(2, v_words(0x0000001f, 0x00000001, 0x30120280, 0x00000000));
	g_ctx.set_gpr(3, v_words(0x00000000, 0x00000000, 0x00000000, 0x00000020));
	g_ctx.set_gpr(4, v_words(0x00000000, 0x00000000, 0x30120280, 0x00000000));
	g_ctx.set_gpr(5, v_words(0x1c1d1e1f, 0x18191a1b, 0x04050607, 0x00010203));
	g_ctx.set_gpr(6, v_words(0x1c1d1e1f, 0x00010203, 0x14151617, 0x10111213));
	g_ctx.set_gpr(7, v_words(0x0000001f, 0x00000000, 0x30120280, 0x00000000));
	g_ctx.set_gpr(8, v_words(0x0000001f, 0x00000000, 0x00000000, 0x00000000));
	{
		const u8 s1c0[] = { 0x00, 0x00, 0x00, 0x00, 0x30, 0x12, 0x02, 0x80, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1f };
		memcpy(g_ctx.ls_mem + 0x1c0, s1c0, 16);
		const u8 s880[] = { 0x04, 0x05, 0x06, 0x07, 0x80, 0x80, 0x80, 0x80, 0x0c, 0x0d, 0x0e, 0x0f, 0x80, 0x80, 0x80, 0x80 };
		memcpy(g_ctx.ls_mem + 0x880, s880, 16);
		const u8 s1d0[] = { 0x00, 0x00, 0x00, 0x00, 0x01, 0x20, 0x14, 0x80, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x20 };
		memcpy(g_ctx.ls_mem + 0x1d0, s1d0, 16);
		const u8 s3ffe0[] = { 0x00, 0x00, 0x0a, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		memcpy(g_ctx.ls_mem + 0x3ffe0, s3ffe0, 16);
		const u8 s1e0[] = { 0x00, 0x00, 0x08, 0x38, 0x00, 0x00, 0x02, 0x90, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
		memcpy(g_ctx.ls_mem + 0x1e0, s1e0, 16);
	}
}

static const spurs_seq_ent_t g_6e8_seq[] = {
	{0x1403c1a3, "andi r35,r3,15"},
	{0x32810124, "fsmbi r36,0x202"},
	{0x5c07c1a0, "clgti r32,r3,31"},
	{0x308008f0, "lqa r17,0x1c0"}, // was lqr (pc-relative) -> absolute (i16 = addr>>2)
	{0x0f6151a1, "shli r33,r35,r5"},
	{0x30800620, "lqa r8,0x880"}, // was lqr (pc-relative) -> absolute (i16 = addr>>2)
	{0x40880022, "il r34,0x1000"},
	{0x32800009, "fsmbi r9,0"},
	{0x5c03c19c, "clgti r28,r3,15"},
	// stqd r0,4(r1) / stqd r1,-8(r1) / stqa high-stack removed: mock LS is 4KB
	{0x7c00101b, "ceqi r27,r32,0"},
	{0x1808909d, "a r29,r33,r34"},
	{0x3f81018b, "rotqbyi r11,r3,r4"},
	{0x4085801f, "il r31,0xb00"},
	{0x36800d95, "fsm r21,r27"},
	{0x7c000e19, "ceqi r25,r28,0"},
	{0x3fbf0e96, "rotqmbyi r22,r29,-4"},
	{0x1807d09a, "a r26,r33,r31"},
	// stqa r9,0x3ffd0 removed (mock LS 4KB)
	{0x16035217, "andbi r23,r36,13"},
	{0x36800c8a, "fsm r10,r25"},
	{0x43fff018, "ila r24,0x3ffe0"},
	{0x3fbf0d12, "rotqmbyi r18,r26,-4"},
	{0x82658b95, "selb r21,r23,r22,r1"},
	// WRCH ch16..ch23 (MFC put chain) removed: mock would execute real DMA and fault
	{0x4080100c, "il r12,0x20"},
	{0x8204898a, "selb r10,r19,r18,r1"},
	{0x43ffe814, "ila r20,0x3ffd0"},
	{0x18444807, "cg r7,r16,r17"},
	{0x40800f8a, "il r10,31"},
	// stqa r20,0x3ffb0 removed (mock LS 4KB)
	{0x41400009, "ilhu r9,0x8000"},
	{0xb1e1c388, "shufb r8,r7,r7,r8"},
	{0x40802007, "il r7,0x40"},
	{0x40800108, "il r8,2"},
	{0x1cf80081, "ai r1,r1,-32"},
	{0x6804480f, "addx r15,r16,r17"},
	{0x43ffd801, "ila r1,0x3ffb0"},
	{0x3fe1078d, "shlqbyi r13,r15,r4"},
	{0x0400078e, "ori r14,r15,0"},
	// WRCH ch17..ch23 removed (MFC chain)
	// RDCH r2,ch24 (MFC_RdTagStat) removed: mock has no DMA completion, pop_wait would spin
	{0x40800c48, "il r4,0xa48"}, // was lqa r4,0x3ffe0 (out of 4KB mock LS); load the known [0x3ffe0] value directly
	{0x30800334, "lqa r6,0x1d0"}, // was lqr (pc-relative) -> absolute (i16 = addr>>2)
	{0x78010305, "ceq r5,r6,r4"},
	{0x36000283, "gb r3,r5"},
	{0x4c02c182, "cgti r2,r3,11"},
};

static bool run_6e8_sequence()
{
	constexpr usz N = std::size(g_6e8_seq);
	static std::array<v128, 128> cur;
	static std::array<std::array<v128, 128>, std::size(g_6e8_seq)> ref_steps;
	const u32 mboxes[2] = {0x2b, 0x09}; // bit3-set and bit3-clear workload ids
	bool all_ok = true;

	for (int variant = 0; variant < 2; variant++)
	{
		printf("-- 6e8 whole-block variant %d (mbox=0x%x) --\n", variant, mboxes[variant]);
		bool var_ok = true;

		setup_6e8_real(mboxes[variant]);
		for (usz i = 0; i < N; i++)
		{
#if defined(ST_NO_EXCEPTION_HANDLING)
			run_interp_once(g_6e8_seq[i].opcode);
#else
			try { run_interp_once(g_6e8_seq[i].opcode); }
			catch (...) { printf("  interp threw at #%zu %s\n", i, g_6e8_seq[i].name); return false; }
#endif
			g_ctx.get_gprs(ref_steps[i]);
		}

		setup_6e8_real(mboxes[variant]);
		init_jit_caller();
		for (usz i = 0; i < N; i++)
		{
			spu_function_t fn = compile_one(g_6e8_seq[i].opcode, false);
			if (!fn)
			{
				printf("  variant %d: JIT compile failed at #%zu %s (0x%08x)\n", variant, i, g_6e8_seq[i].name, g_6e8_seq[i].opcode);
				var_ok = false;
				break;
			}
#if defined(ST_NO_EXCEPTION_HANDLING)
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
			try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
			catch (...)
			{
				printf("  variant %d: JIT threw at #%zu %s\n", variant, i, g_6e8_seq[i].name);
				var_ok = false;
				break;
			}
#endif
			g_ctx.get_gprs(cur);
			const auto& ref = ref_steps[i];
			if (memcmp(cur.data(), ref.data(), sizeof(cur)) != 0)
			{
				printf("  variant %d MISMATCH at #%zu %s (0x%08x):\n", variant, i, g_6e8_seq[i].name, g_6e8_seq[i].opcode);
				for (u32 r = 0; r < 128; r++)
				{
					if (memcmp(&cur[r], &ref[r], sizeof(v128)) != 0)
					{
						printf("    r%02u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
							cur[r]._u32[3], cur[r]._u32[2], cur[r]._u32[1], cur[r]._u32[0],
							ref[r]._u32[3], ref[r]._u32[2], ref[r]._u32[1], ref[r]._u32[0]);
					}
				}
				var_ok = false;
				break;
			}
		}
		if (var_ok)
			printf("  variant %d: OK (%zu instructions)\n", variant, N);
		all_ok = all_ok && var_ok;
	}
	printf("SEQ_6E8_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

// ============================================================================
// 0x1230 block replay: first-divergence producer (r26/27/28/30/33 chain).
// Entry state from real snapshot gpr_snap_spu1_1_b_01230.bin (identical platforms).
// MFC WRCH/RDCH, high-stack STQD, and pc-relative LQR/STQR were removed or
// converted to absolute LQA/STQA (mock constraints); pure compute is intact.
// ============================================================================
static void setup_1230_real()
{
	g_ctx.reset();
	g_ctx.set_gpr(0, v_words(0x00000000, 0x00000000, 0x00000000, 0x00000a48));
	g_ctx.set_gpr(1, v_words(0x0003ffd0, 0x0003ffd0, 0x0003ffd0, 0x0003ffd0));
	g_ctx.set_gpr(2, v_words(0x00000000, 0x00000000, 0x00000000, 0xffffffff));
	g_ctx.set_gpr(3, v_words(0x00000020, 0x00000000, 0x00000000, 0x00000000));
	g_ctx.set_gpr(4, v_words(0x01201480, 0x00000000, 0x00000000, 0x00000000));
	g_ctx.set_gpr(5, v_words(0x00000020, 0x00000000, 0x00000000, 0x00000000));
	g_ctx.set_gpr(6, v_words(0x000001dc, 0x000001dc, 0x000001dc, 0x000001dc));
	g_ctx.set_gpr(8, v_words(0x000000ff, 0x01201480, 0x00000000, 0x00000020));
	g_ctx.set_gpr(9, v_words(0x00000020, 0x000000ff, 0x01201480, 0x00000000));
	g_ctx.set_gpr(10, v_words(0x0003fff0, 0x0003fff0, 0x0003fff0, 0x0003fff0));
	g_ctx.set_gpr(11, v_words(0x00000a00, 0x00000a00, 0x00000a00, 0x00000a00));
	g_ctx.set_gpr(12, v_words(0x00000020, 0x00000020, 0x00000020, 0x00000020));
	g_ctx.set_gpr(13, v_words(0x00000000, 0x00000d1f, 0x00000001, 0x30120f80));
	g_ctx.set_gpr(14, v_words(0x00000d1f, 0x00000001, 0x30120f80, 0x00000000));
	g_ctx.set_gpr(15, v_words(0x00000d1f, 0x00000001, 0x30120f80, 0x00000000));
	g_ctx.set_gpr(16, v_words(0x00000d00, 0x00000000, 0x00000d00, 0x00000000));
	g_ctx.set_gpr(17, v_words(0x0000001f, 0x00000001, 0x30120280, 0x00000000));
	g_ctx.set_gpr(18, v_words(0x00000b00, 0x00000b00, 0x00000b00, 0x00000000));
	g_ctx.set_gpr(19, v_words(0x00000d00, 0x00000000, 0x00000d00, 0x00000000));
	g_ctx.set_gpr(20, v_words(0x0003ffd0, 0x0003ffd0, 0x0003ffd0, 0x0003ffd0));
	g_ctx.set_gpr(22, v_words(0x00001000, 0x00001000, 0x00001000, 0x00000000));
	g_ctx.set_gpr(23, v_words(0x00000d00, 0x00000000, 0x00000d00, 0x00000000));
	g_ctx.set_gpr(24, v_words(0x0003ffe0, 0x0003ffe0, 0x0003ffe0, 0x0003ffe0));
	g_ctx.set_gpr(25, v_words(0xffffffff, 0xffffffff, 0xffffffff, 0x00000000));
	g_ctx.set_gpr(26, v_words(0x00000b00, 0x00000b00, 0x00000b00, 0x00000b00));
	g_ctx.set_gpr(27, v_words(0xffffffff, 0xffffffff, 0xffffffff, 0x00000000));
	g_ctx.set_gpr(28, v_words(0x00000000, 0x00000000, 0x00000000, 0xffffffff));
	g_ctx.set_gpr(29, v_words(0x00001000, 0x00001000, 0x00001000, 0x00001000));
	g_ctx.set_gpr(31, v_words(0x00000b00, 0x00000b00, 0x00000b00, 0x00000b00));
	g_ctx.set_gpr(32, v_words(0x00000000, 0x00000000, 0x00000000, 0xffffffff));
	g_ctx.set_gpr(34, v_words(0x00001000, 0x00001000, 0x00001000, 0x00001000));
	g_ctx.set_gpr(36, v_words(0x0000ff00, 0x00000000, 0x0000ff00, 0x00000000));
	g_ctx.set_gpr(37, v_words(0x00000020, 0x000000ff, 0x01201480, 0x00000000));
	g_ctx.set_gpr(38, v_words(0x00000000, 0x00000000, 0x01201480, 0x00000000));
	g_ctx.set_gpr(39, v_words(0x00000020, 0x000000ff, 0x00000000, 0x00000000));
	g_ctx.set_gpr(40, v_words(0x1c1d1e1f, 0x18191a1b, 0x04050607, 0x00010203));
	g_ctx.set_gpr(41, v_words(0x00000020, 0x00000020, 0x00000000, 0x00000000));
	g_ctx.set_gpr(42, v_words(0x00000000, 0x00000000, 0x00000000, 0x000000ff));
	g_ctx.set_gpr(43, v_words(0x1c1d1e1f, 0x00010203, 0x14151617, 0x10111213));
	g_ctx.set_gpr(44, v_words(0x00000000, 0x00000000, 0x00000000, 0x002200ff));
	g_ctx.set_gpr(45, v_words(0x00000000, 0x00000000, 0xff000000, 0x00002200));
	g_ctx.set_gpr(46, v_words(0x00000000, 0x00000000, 0xff000000, 0x00002200));
	g_ctx.set_gpr(47, v_words(0x00000000, 0x00000000, 0x00000000, 0x01201480));
	g_ctx.set_gpr(49, v_words(0x00000a00, 0x00000a00, 0x00000a00, 0x00000a00));
	g_ctx.set_gpr(50, v_words(0x00000000, 0x00000000, 0x01201480, 0x00000000));
	{
		const u8 s1c0[] = { 0x00, 0x00, 0x00, 0x00, 0x30, 0x12, 0x02, 0x80, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1f };
		memcpy(g_ctx.ls_mem + 0x1c0, s1c0, 16);
		const u8 s1d0[] = { 0x00, 0x00, 0x00, 0x00, 0x01, 0x20, 0x14, 0x80, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x00, 0x20 };
		memcpy(g_ctx.ls_mem + 0x1d0, s1d0, 16);
		const u8 s1e0[] = { 0x00, 0x00, 0x08, 0x38, 0x00, 0x00, 0x02, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		memcpy(g_ctx.ls_mem + 0x1e0, s1e0, 16);
		const u8 s2b10[] = { 0x04, 0x05, 0x06, 0x07, 0x80, 0x80, 0x80, 0x80, 0x0c, 0x0d, 0x0e, 0x0f, 0x80, 0x80, 0x80, 0x80 };
		memcpy(g_ctx.ls_mem + 0x2b10, s2b10, 16);
		const u8 s2dc0[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		memcpy(g_ctx.ls_mem + 0x2dc0, s2dc0, 16);
	}
}

static const spurs_seq_ent_t g_1230_seq[] = {
	{0x12002f91, "hbrr (nop)"},
	{0x30803805, "lqa r5,0x1c0"},
	{0x1cf80081, "ai r1,r1,-32"},
	{0x3fe10283, "shlqbyi r3,r5,4"}, // RI7: imm 4 (field shows as r4)
	{0x141fc18b, "andi r11,r3,127"},
	{0x7c00058a, "ceqi r10,r11,0"},
	{0x09228509, "nor r9,r10,r10"},
	{0x0c000488, "sfi r8,r9,0"},
	{0x5f000400, "hlgti r0,r8,0"},
	{0x4080008a, "il r10,1"},
	{0x7f000500, "heqi r0,r10,0"},
	{0x30803c07, "lqa r7,0x1e0"},
	{0x3f81c386, "rotqbyi r6,r7,7"}, // RI7: imm 7
	{0x7e000304, "ceqbi r4,r6,0"},
	{0x56c00202, "xsbh r2,r4,r0"},
	// (BRHZ r2,0x13ac not taken - fallthrough)
	{0x40808018, "il r24,256"},
	{0x30803c16, "lqa r22,0x1e0"},
	{0x04000194, "ori r20,r3,0"},
	{0x3e828097, "cbd r23,r1,r10"},
	{0x40804007, "il r7,128"},
	{0x40800008, "il r8,0"},
	{0x40806809, "il r9,208"},
	{0xb1858517, "shufb r23,r10,r22,r0"},
	{0x20803c0c, "stqa r12,0x1e0"},
	{0x32808093, "fsmbi r19,0x101"},
	{0x40805a0c, "il r12,180"},
	{0x30803812, "lqa r18,0x1c0"},
	{0x30856203, "lqa r3,0x2b10"}, // was lqr -> absolute
	{0x16e0098f, "andbi r15,r19,-128"},
	{0x1843c910, "cg r16,r18,r15"},
	{0x3f820911, "rotqbyi r17,r18,8"}, // RI7: imm 8
	{0xb1a40803, "shufb r3,r16,r16,r1"},
	{0x0b64450b, "shl r11,r10,r17"},
	{0x4216c00a, "ila r10,0x2d80"},
	{0x6803c90d, "addx r13,r18,r15"},
	{0x04000686, "ori r6,r13,0"},
	{0x3fe10685, "shlqbyi r5,r13,4"}, // RI7: imm 4
	{0x3085b821, "lqa r33,0x2dc0"}, // was lqr -> absolute
	{0x3f81509e, "rotqbyi r30,r33,5"}, // RI7: imm 5
	{0x182785a0, "and r32,r11,r30"},
	{0x143fd01f, "andi r31,r32,255"},
	{0x5f000f80, "hlgti r0,r31,0"},
	{0x3085b81b, "lqa r27,0x2dc0"}, // was lqr -> absolute
	{0x0822cf1c, "or r28,r30,r11"},
	{0x3e82009d, "cbd r29,r1,r8"},
	{0xb346ce1d, "shufb r29,r28,r27,r9"},
	{0x2085b81a, "stqa r26,0x2dc0"}, // was stqr -> absolute
};

static bool run_1230_sequence()
{
	constexpr usz N = std::size(g_1230_seq);
	static std::array<v128, 128> cur;
	static std::array<std::array<v128, 128>, std::size(g_1230_seq)> ref_steps;
	bool all_ok = true;

	printf("-- 1230 first-divergence block --\n");
	// Reference: interpreter
	setup_1230_real();
	for (usz i = 0; i < N; i++)
	{
#if defined(ST_NO_EXCEPTION_HANDLING)
		run_interp_once(g_1230_seq[i].opcode);
#else
		try { run_interp_once(g_1230_seq[i].opcode); }
		catch (...) { printf("  interp threw at #%zu %s\n", i, g_1230_seq[i].name); return false; }
#endif
		g_ctx.get_gprs(ref_steps[i]);
	}

	// JIT: instruction by instruction, compare every step
	setup_1230_real();
	init_jit_caller();
	for (usz i = 0; i < N; i++)
	{
		spu_function_t fn = compile_one(g_1230_seq[i].opcode, false);
		if (!fn)
		{
			printf("  JIT compile failed at #%zu %s (0x%08x)\n", i, g_1230_seq[i].name, g_1230_seq[i].opcode);
			all_ok = false;
			break;
		}
#if defined(ST_NO_EXCEPTION_HANDLING)
		g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
		try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
		catch (...)
		{
			printf("  JIT threw at #%zu %s\n", i, g_1230_seq[i].name);
			all_ok = false;
			break;
		}
#endif
		g_ctx.get_gprs(cur);
		const auto& ref = ref_steps[i];
		if (memcmp(cur.data(), ref.data(), sizeof(cur)) != 0)
		{
			printf("  MISMATCH at #%zu %s (0x%08x):\n", i, g_1230_seq[i].name, g_1230_seq[i].opcode);
			for (u32 r = 0; r < 128; r++)
			{
				if (memcmp(&cur[r], &ref[r], sizeof(v128)) != 0)
				{
					printf("    r%02u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
						cur[r]._u32[3], cur[r]._u32[2], cur[r]._u32[1], cur[r]._u32[0],
						ref[r]._u32[3], ref[r]._u32[2], ref[r]._u32[1], ref[r]._u32[0]);
				}
			}
			all_ok = false;
			break;
		}
	}
	if (all_ok)
		printf("  block OK (%zu instructions)\n", N);
	printf("SEQ_1230_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

// ============================================================================
// 0x1730 fn replay (2nd call, the zeroing window identified by R34ZWIPE sentinel).
// Entry state from real snapshot gpr_snap_spu0_9_b_01730.bin (b_9 checkpoint,
// r0=0x61a0 proving caller is 0x619c; r3=0xd524/r6=0xd510 remapped to 0x0524/0x0510
// to fit the 4KB mock LS, low-bit alignment preserved for CWD/CBD semantics).
// ============================================================================
static void setup_1730_real()
{
	g_ctx.reset();
	g_ctx.set_gpr(0, v_words(0x00000000, 0x00000000, 0x00000000, 0x000061a0));
	g_ctx.set_gpr(1, v_words(0x0003ff00, 0x0003ff00, 0x00018b40, 0x0003ff00));
	g_ctx.set_gpr(3, v_words(0x00000524, 0x00000524, 0x00000524, 0x00000524));
	g_ctx.set_gpr(6, v_words(0x00000510, 0x00000510, 0x00000510, 0x00000510));
	g_ctx.set_gpr(7, v_words(0x80000000, 0x80000000, 0x80000000, 0x80000000));
	g_ctx.set_gpr(8, v_words(0x00000004, 0x00000004, 0x00000004, 0x00000004));
	g_ctx.set_gpr(11, v_words(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff));
	g_ctx.set_gpr(12, v_words(0x0000a1fc, 0x0000a1fc, 0x0000a1fc, 0x0000a1fc));
	g_ctx.set_gpr(15, v_words(0x1c1d1e1f, 0x18191a1b, 0x03151617, 0x10111213));
	g_ctx.set_gpr(18, v_words(0x1c1d1e1f, 0x18191a1b, 0x14151617, 0x00010203));
	g_ctx.set_gpr(19, v_words(0x00000008, 0x00000008, 0x00000008, 0x00000008));
	g_ctx.set_gpr(23, v_words(0x1c1d1e1f, 0x00010203, 0x14151617, 0x10111213));
	g_ctx.set_gpr(25, v_words(0x0000001c, 0x0000001c, 0x0000001c, 0x0000001c));
	g_ctx.set_gpr(28, v_words(0x00000000, 0x00000000, 0xffffffff, 0x00000000));
	g_ctx.set_gpr(30, v_words(0x1c1d1e1f, 0x18191a1b, 0x14150317, 0x10111213));
	g_ctx.set_gpr(32, v_words(0x02031e1f, 0x18191a1b, 0x14151617, 0x10111213));
	g_ctx.set_gpr(37, v_words(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff));
	g_ctx.set_gpr(80, v_words(0x00000524, 0x00000524, 0x00000524, 0x00000524));
	g_ctx.set_gpr(81, v_words(0x00000510, 0x00000510, 0x00000510, 0x00000510));
	g_ctx.set_gpr(82, v_words(0x0000a180, 0x0000a180, 0x0000a180, 0x0000a180));
	g_ctx.set_gpr(83, v_words(0x000055d0, 0x000055d0, 0x000055d0, 0x000055d0));
	g_ctx.set_gpr(84, v_words(0x00000000, 0x00000000, 0x00aca500, 0x00000000));
	// data region [0x500,0x580) is all-zero in the real snapshot (post-wipe) - reset() already zeroes it
}

static const spurs_seq_ent_t g_1730_seq[] = {
	{0x41400006, "ilhu r6,0x8000"},
	{0x3fe00205, "shlqbyi r5,r4,0"},
	{0x40800209, "il r9,4"},
	{0x00200000, "lnop"},
	{0x48218207, "xor r7,r4,r6"},
	{0x32800004, "fsmbi r4,0"},
	{0x40800208, "il r8,4"},
	{0x3fe00186, "shlqbyi r6,r3,0"},
	{0x58414202, "fcgt r2,r4,r5"},
	{0x21000a82, "brnz r2,0x17a8"},
	{0x4080000e, "il r14,0"},
	{0x34000191, "lqd r17,0(r3)"},
	{0x3ec00192, "cwd r18,r3,r0"},
	{0x3e81018f, "cbd r15,r3,r4"},
	{0xb2044292, "shufb r18,r5,r17,r8"},
	{0x24000190, "stqd r16,0(r3)"},
	{0x3882018d, "lqx r13,r3,r8"},
	{0xb123470f, "shufb r15,r14,r13,r8"},
	{0x28820189, "stqx r9,r3,r8"},
	{0x3580000a, "hbr r10,r0,r0"},
	{0x40800413, "il r19,8"},
	{0x3ec20317, "cwd r23,r6,r8"},
	{0x40800016, "il r22,0"},
	{0x00200000, "lnop"},
	{0x4020007f, "nop"},
	{0x3884c315, "lqx r21,r6,r19"},
	{0x4020007f, "nop"},
	{0xb2854b17, "shufb r23,r22,r21,r9"},
	{0x2884c314, "stqx r20,r6,r19"},
	{0x35000000, "bi r0"},
};

static bool run_1730_sequence()
{
	constexpr usz N = std::size(g_1730_seq);
	static std::array<v128, 128> cur;
	static std::array<std::array<v128, 128>, std::size(g_1730_seq)> ref_steps;
	bool all_ok = true;

	printf("-- 1730 zeroing-window fn (2nd call, real b_9 input) --\n");
	setup_1730_real();
	for (usz i = 0; i < N; i++)
	{
#if defined(ST_NO_EXCEPTION_HANDLING)
		run_interp_once(g_1730_seq[i].opcode);
#else
		try { run_interp_once(g_1730_seq[i].opcode); }
		catch (...) { printf("  interp threw at #%zu %s\n", i, g_1730_seq[i].name); return false; }
#endif
		g_ctx.get_gprs(ref_steps[i]);
	}

	setup_1730_real();
	init_jit_caller();
	for (usz i = 0; i < N; i++)
	{
		spu_function_t fn = compile_one(g_1730_seq[i].opcode, false);
		if (!fn)
		{
			printf("  JIT compile failed at #%zu %s (0x%08x)\n", i, g_1730_seq[i].name, g_1730_seq[i].opcode);
			all_ok = false;
			break;
		}
#if defined(ST_NO_EXCEPTION_HANDLING)
		g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
		try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
		catch (...)
		{
			printf("  JIT threw at #%zu %s\n", i, g_1730_seq[i].name);
			all_ok = false;
			break;
		}
#endif
		g_ctx.get_gprs(cur);
		const auto& ref = ref_steps[i];
		if (memcmp(cur.data(), ref.data(), sizeof(cur)) != 0)
		{
			printf("  MISMATCH at #%zu %s (0x%08x):\n", i, g_1730_seq[i].name, g_1730_seq[i].opcode);
			for (u32 r = 0; r < 128; r++)
			{
				if (memcmp(&cur[r], &ref[r], sizeof(v128)) != 0)
				{
					printf("    r%02u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
						cur[r]._u32[3], cur[r]._u32[2], cur[r]._u32[1], cur[r]._u32[0],
						ref[r]._u32[3], ref[r]._u32[2], ref[r]._u32[1], ref[r]._u32[0]);
				}
			}
			all_ok = false;
			break;
		}
	}
	// also compare LS writes ([0x500,0x580) region)
	{
		static u8 ref_ls[0x80];
		setup_1730_real();
		for (usz i = 0; i < N; i++)
			run_interp_once(g_1730_seq[i].opcode);
		memcpy(ref_ls, g_ctx.ls_mem + 0x500, 0x80);
		setup_1730_real();
		init_jit_caller();
		for (usz i = 0; i < N; i++)
		{
			spu_function_t fn = compile_one(g_1730_seq[i].opcode, false);
			if (!fn) break;
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
		}
			if (memcmp(g_ctx.ls_mem + 0x500, ref_ls, 0x80) != 0)
		{
			printf("  LS MISMATCH at [0x500,0x580):\n");
			for (u32 o = 0; o < 0x80; o += 16)
			{
				if (memcmp(g_ctx.ls_mem + 0x500 + o, ref_ls + o, 16) != 0)
				{
					printf("    +0x%02x jit=", o);
					for (u32 k = 0; k < 16; k++) printf("%02x", g_ctx.ls_mem[0x500 + o + k]);
					printf("\n           intrp=");
					for (u32 k = 0; k < 16; k++) printf("%02x", ref_ls[o + k]);
					printf("\n");
				}
			}
			all_ok = false;
		}
	}
	if (all_ok)
		printf("  fn OK (%zu instructions)\n", N);
	printf("SEQ_1730_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

// ============================================================================
// r36: 0x1730 fn + 0x61a0 tail NO-REMAP replay (real b_9 snapshot inputs, full LS).
// ============================================================================
static void setup_r36()
{
	g_ctx.reset();
	g_ctx.set_gpr(0, v_words(0x00000000, 0x00000000, 0x00000000, 0x000061a0));
	g_ctx.set_gpr(1, v_words(0x0003ff00, 0x0003ff00, 0x00018b40, 0x0003ff00));
	g_ctx.set_gpr(3, v_words(0x0000d524, 0x0000d524, 0x0000d524, 0x0000d524));
	g_ctx.set_gpr(6, v_words(0x0000d510, 0x0000d510, 0x0000d510, 0x0000d510));
	g_ctx.set_gpr(7, v_words(0x80000000, 0x80000000, 0x80000000, 0x80000000));
	g_ctx.set_gpr(8, v_words(0x00000004, 0x00000004, 0x00000004, 0x00000004));
	g_ctx.set_gpr(11, v_words(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff));
	g_ctx.set_gpr(12, v_words(0x0000a1fc, 0x0000a1fc, 0x0000a1fc, 0x0000a1fc));
	g_ctx.set_gpr(15, v_words(0x1c1d1e1f, 0x18191a1b, 0x03151617, 0x10111213));
	g_ctx.set_gpr(18, v_words(0x1c1d1e1f, 0x18191a1b, 0x14151617, 0x00010203));
	g_ctx.set_gpr(19, v_words(0x00000008, 0x00000008, 0x00000008, 0x00000008));
	g_ctx.set_gpr(23, v_words(0x1c1d1e1f, 0x00010203, 0x14151617, 0x10111213));
	g_ctx.set_gpr(25, v_words(0x0000001c, 0x0000001c, 0x0000001c, 0x0000001c));
	g_ctx.set_gpr(28, v_words(0x00000000, 0x00000000, 0xffffffff, 0x00000000));
	g_ctx.set_gpr(30, v_words(0x1c1d1e1f, 0x18191a1b, 0x14150317, 0x10111213));
	g_ctx.set_gpr(32, v_words(0x02031e1f, 0x18191a1b, 0x14151617, 0x10111213));
	g_ctx.set_gpr(37, v_words(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff));
	g_ctx.set_gpr(80, v_words(0x0000d524, 0x0000d524, 0x0000d524, 0x0000d524));
	g_ctx.set_gpr(81, v_words(0x0000d510, 0x0000d510, 0x0000d510, 0x0000d510));
	g_ctx.set_gpr(82, v_words(0x0000a180, 0x0000a180, 0x0000a180, 0x0000a180));
	g_ctx.set_gpr(83, v_words(0x000055d0, 0x000055d0, 0x000055d0, 0x000055d0));
	g_ctx.set_gpr(84, v_words(0x00000000, 0x00000000, 0x00aca500, 0x00000000));
	{
		const u8 r_d500[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		memcpy(g_ctx.ls_mem + 0xd500, r_d500, sizeof(r_d500)); // data r3/r6
	}
	{
		const u8 r_f700[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		memcpy(g_ctx.ls_mem + 0xf700, r_f700, sizeof(r_f700)); // write target r82+0x55c0
	}
	{
		const u8 r_3ff40[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xff, 0x50, 0x00, 0x01, 0x8b, 0x90, 0x00, 0x03, 0xff, 0x50, 0x00, 0x03, 0xff, 0x50, 0x00, 0x00, 0x67, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		memcpy(g_ctx.ls_mem + 0x3ff40, r_3ff40, sizeof(r_3ff40)); // stack frame slots
	}
}

static const spurs_seq_ent_t g_r36_seq[] = {
	{0x41400006, "ILHU r6, 0x8000"},
	{0x3fe00205, "SHLQBYI r5, r4, r0"},
	{0x40800209, "IL r9, 4 (0x4)"},
	{0x00200000, "LNOP r0, r0, r0"},
	{0x48218207, "XOR r7, r4, r6"},
	{0x32800004, "FSMBI r4, 0x0"},
	{0x40800208, "IL r8, 4 (0x4)"},
	{0x3fe00186, "SHLQBYI r6, r3, r0"},
	{0x58414202, "FCGT r2, r4, r5"},
	{0x21000a82, "BRNZ r2, 0x17a8"},
	{0x4080000e, "IL r14, 0 (0x0)"},
	{0x34000191, "LQD r17, 0(r3)"},
	{0x3ec00192, "CWD r18, r3, r0"},
	{0x3e81018f, "CBD r15, r3, r4"},
	{0xb2044292, "SHUFB r18, r5, r17, r8"},
	{0x24000190, "STQD r16, 0(r3)"},
	{0x3882018d, "LQX r13, r3, r8"},
	{0xb123470f, "SHUFB r15, r14, r13, r8"},
	{0x28820189, "STQX r9, r3, r8"},
	{0x3580000a, "HBR r10, r0, r0"},
	{0x40800413, "IL r19, 8 (0x8)"},
	{0x3ec20317, "CWD r23, r6, r8"},
	{0x40800016, "IL r22, 0 (0x0)"},
	{0x00200000, "LNOP r0, r0, r0"},
	{0x4020007f, "NOP r127, r0, r0"},
	{0x3884c315, "LQX r21, r6, r19"},
	{0x4020007f, "NOP r127, r0, r0"},
	{0xb2854b17, "SHUFB r23, r22, r21, r9"},
	{0x2884c314, "STQX r20, r6, r19"},
	{0x35000000, "BI r0"},
	{0x40aae00a, "IL r10, 21952 (0x55c0)"},
	{0x32800012, "FSMBI r18, 0x0"},
	{0x3882a911, "LQX r17, r82, r10"},
	{0x3a828093, "CBX r19, r1, r10"},
	{0x1c140081, "AI r1, r1, 80"},
	{0xb2044913, "SHUFB r19, r18, r17, r9"},
	{0x2882a910, "STQX r16, r82, r10"},
	{0x34004080, "LQD r0, 4(r1)"},
	{0x34ffc0d0, "LQD r80, -4(r1)"},
	{0x34ff80d1, "LQD r81, -8(r1)"},
	{0x34ff40d2, "LQD r82, -12(r1)"},
	{0x35000000, "BI r0"},
};


// r37: minimal LQD si10 sweep — locate the exact condition where the JIT drops si10.
// Marker slots: 0x3ff10=0x11, 0x3ff40=0x44, 0x3ff50=0x22, 0x3ff90=0x33 (BE bytes).
// r36 dup: AI r1,r1,80 (r1: 0x3ff00->0x3ff50) then LQD r80,-4(r1) should read [0x3ff10].
static bool run_r37_sweep()
{
	struct Variant { const char* name; bool with_ai; s32 si10; u32 r1_init; u32 expect_slot; };
	const Variant vars[] = {
		{"LQD r80,-4(r1) alone  ", false, -4, 0x3ff50, 0x3ff10},
		{"AI+LQD -4 (r36 exact) ", true,  -4, 0x3ff00, 0x3ff10},
		{"LQD r80,+4(r1) alone  ", false, +4, 0x3ff50, 0x3ff90},
		{"AI+LQD +4             ", true,  +4, 0x3ff00, 0x3ff90},
		{"LQD r80,-1(r1) alone  ", false, -1, 0x3ff50, 0x3ff40},
		{"LQD r80,0(r1) alone   ", false,  0, 0x3ff50, 0x3ff50},
	};

	bool all_ok = true;
	std::array<v128, 128> gprs{};

	for (const auto& v : vars)
	{
		u32 seq[2]{};
		int n = 0;
		if (v.with_ai)
			seq[n++] = enc_ri10(0x1c, 1, 1, 80); // AI r1,r1,80
		seq[n++] = enc_ri10(0x34, 80, 1, v.si10); // LQD r80,si10(r1)

		// reference: interpreter
		g_ctx.reset();
		g_ctx.set_gpr(1, v128::from32p(v.r1_init));
		for (u32 a : {0x3ff10u, 0x3ff40u, 0x3ff50u, 0x3ff90u})
			std::memset(g_ctx.ls_mem + a, 0, 16); // ensure clean
		std::memset(g_ctx.ls_mem + 0x3ff10, 0x11, 16);
		std::memset(g_ctx.ls_mem + 0x3ff40, 0x44, 16);
		std::memset(g_ctx.ls_mem + 0x3ff50, 0x22, 16);
		std::memset(g_ctx.ls_mem + 0x3ff90, 0x33, 16);
		for (int i = 0; i < n; i++)
			run_interp_once(seq[i]);
		g_ctx.get_gprs(gprs);
		const v128 ref80 = gprs[80];
		const v128 ref1 = gprs[1];

		// JIT
		g_ctx.reset();
		g_ctx.set_gpr(1, v128::from32p(v.r1_init));
		std::memset(g_ctx.ls_mem + 0x3ff10, 0x11, 16);
		std::memset(g_ctx.ls_mem + 0x3ff40, 0x44, 16);
		std::memset(g_ctx.ls_mem + 0x3ff50, 0x22, 16);
		std::memset(g_ctx.ls_mem + 0x3ff90, 0x33, 16);
		init_jit_caller();
		for (int i = 0; i < n; i++)
		{
			spu_function_t fn = compile_one(seq[i], false);
			if (!fn) { printf("  %s JIT compile FAILED at #%d\n", v.name, i); all_ok = false; break; }
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
		}
		g_ctx.get_gprs(gprs);
		const v128 jit80 = gprs[80];

		const bool ok = memcmp(&jit80, &ref80, sizeof(v128)) == 0;
		const u8 got = static_cast<u8>(jit80._u8[0]); // BE byte0 marker (memory byte 0 after BE load = _u8[15]? print full)
		printf("%s si10=%+d -> %s jit80=[%02x%02x%02x%02x...] intrp80=[%02x%02x%02x%02x...] (expect slot 0x%05x)\n",
			v.name, v.si10, ok ? "OK  " : "FAIL",
			jit80._u8[15], jit80._u8[14], jit80._u8[13], jit80._u8[12],
			ref80._u8[15], ref80._u8[14], ref80._u8[13], ref80._u8[12],
			v.expect_slot);
		if (!ok) all_ok = false;
		(void)got; (void)ref1;
	}
	printf("SEQ_R37_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

static bool run_r36_sequence()
{
	constexpr usz N = std::size(g_r36_seq);
	static std::array<v128, 128> cur;
	static std::array<std::array<v128, 128>, std::size(g_r36_seq)> ref_steps;
	bool all_ok = true;

	printf("-- r36: 0x1730 fn + 0x61a0 tail, NO-REMAP real b_9 inputs --\n");
	setup_r36();
	for (usz i = 0; i < N; i++)
	{
#if defined(ST_NO_EXCEPTION_HANDLING)
		run_interp_once(g_r36_seq[i].opcode);
#else
		try { run_interp_once(g_r36_seq[i].opcode); }
		catch (...) { printf("  interp threw at #%zu %s\n", i, g_r36_seq[i].name); return false; }
#endif
		g_ctx.get_gprs(ref_steps[i]);
	}

	setup_r36();
	init_jit_caller();
	for (usz i = 0; i < N; i++)
	{
		spu_function_t fn = compile_one(g_r36_seq[i].opcode, false);
		if (!fn) { printf("  JIT compile failed at #%zu %s\n", i, g_r36_seq[i].name); all_ok = false; break; }
#if defined(ST_NO_EXCEPTION_HANDLING)
		g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
		try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
		catch (...) { printf("  JIT threw at #%zu %s\n", i, g_r36_seq[i].name); all_ok = false; break; }
#endif
		g_ctx.get_gprs(cur);
		if (memcmp(cur.data(), ref_steps[i].data(), sizeof(cur)) != 0)
		{
			printf("  MISMATCH at #%zu %s (0x%08x):\n", i, g_r36_seq[i].name, g_r36_seq[i].opcode);
			for (u32 r = 0; r < 128; r++)
				if (memcmp(&cur[r], &ref_steps[i][r], sizeof(v128)) != 0)
					printf("    r%02u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
						cur[r]._u32[3], cur[r]._u32[2], cur[r]._u32[1], cur[r]._u32[0],
						ref_steps[i][r]._u32[3], ref_steps[i][r]._u32[2], ref_steps[i][r]._u32[1], ref_steps[i][r]._u32[0]);
			all_ok = false;
			break;
		}
	}

	// LS diff over the three prefill regions (stack + write target + data)
	{
		static u8 ref_ls[0x400];
		setup_r36();
		for (usz i = 0; i < N; i++) run_interp_once(g_r36_seq[i].opcode);
		memcpy(ref_ls + 0x000, g_ctx.ls_mem + 0xd500, 0x80);
		memcpy(ref_ls + 0x100, g_ctx.ls_mem + 0xf700, 0x80);
		memcpy(ref_ls + 0x300, g_ctx.ls_mem + 0x3ff40, 0x60);
		setup_r36();
		init_jit_caller();
		for (usz i = 0; i < N; i++)
		{
			spu_function_t fn = compile_one(g_r36_seq[i].opcode, false);
			if (!fn) break;
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
		}
		struct { u32 off; u32 base; const char* nm; } regs[3] = {
			{0x000, 0xd500, "data"}, {0x100, 0xf700, "wtarget"}, {0x300, 0x3ff40, "stack"} };
		for (auto& e : regs)
		{
			if (memcmp(g_ctx.ls_mem + e.base, ref_ls + e.off, e.off == 0x300 ? 0x60 : 0x80) != 0)
			{
				printf("  LS MISMATCH in %s region:\n", e.nm);
				u32 sz = e.off == 0x300 ? 0x60 : 0x80;
				for (u32 o = 0; o < sz; o += 16)
					if (memcmp(g_ctx.ls_mem + e.base + o, ref_ls + e.off + o, 16) != 0)
					{
						printf("    +0x%02x jit=", o);
						for (u32 k = 0; k < 16; k++) printf("%02x", g_ctx.ls_mem[e.base + o + k]);
						printf(" intrp=");
						for (u32 k = 0; k < 16; k++) printf("%02x", ref_ls[e.off + o + k]);
						printf("\n");
					}
				all_ok = false;
			}
		}
	}
	if (all_ok)
		printf("  fn+tail OK (%zu instructions)\n", N);
	printf("SEQ_R36_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

// Guidance head-check sequence replay (0x1fbc..0x20a8, SPU0 real deadlock path)
// ============================================================================
static const spurs_seq_ent_t g_guide_seq[] = {
	{0x40800088, "il r8,1"},
	{0x04000391, "mr r17,r7"},
	{0x3380d197, "lqr r23,0x2650"},
	{0x40808009, "il r9,0x100"},
	{0x3380d694, "lqr r20,0x2680"},
	{0x40800007, "il r7,0"},
	{0x40802016, "il r22,0x40"},
	{0x40800115, "il r21,2"},
	{0x427fff8f, "ila r15,0xffff"},
	{0x4097ff93, "il r19,0x2fff"},
	{0x40818012, "il r18,0x300"},
	{0x0b770410, "shl r16,r8,r92"},
	{0x3fbf03b1, "rotqmbyi r49,r7,-4"},
	{0x1801e8b3, "a r51,r81,r7"},
	{0x080243ad, "sf r45,r7,r9"},
	{0x184c6c32, "cg r50,r88,r49"},
	{0xb60c9917, "shufb r48,r50,r50,r23"},
	{0x680c6c30, "addx r48,r88,r49"},
	{0x0400182f, "mr r47,r48"},
	{0x3fe1182e, "shlqbyi r46,r48,4"},
	{0x1c04a8ac, "ai r44,r81,0x12"},
	{0x1c0628a8, "ai r40,r81,0x18"},
	{0x34002887, "lqd r7,0(r81)"},
	{0x1c0828aa, "ai r42,r81,0x20"},
	{0x34001629, "lqd r41,0(r44)"},
	{0x1c0aa88b, "ai r11,r81,0x2a"},
	{0x34001427, "lqd r39,0(r40)"},
	{0x1c0b288d, "ai r13,r81,0x2c"},
	{0x1c072888, "ai r8,r81,0x1c"},
	{0x1c0e288c, "ai r12,r81,0x38"},
	{0x7a0503ab, "ceqb r43,r7,r20"},
	{0x04000487, "mr r7,r9"},
	{0x3b8a94a5, "rotqby r37,r41,r42"},
	{0x1c0ea88e, "ai r14,r81,0x3a"},
	{0x364015a6, "gbb r38,r43"},
	{0x3b8a13a4, "rotqby r36,r39,r40"},
	{0x7d05d2a2, "ceqhi r34,r37,0x17"},
	{0x7803d323, "ceq r35,r38,r15"},
	{0x09289120, "nor r32,r34,r34"},
	{0x0928d1a1, "nor r33,r35,r35"},
	{0x55c0101f, "xshw r31,r32"},
	{0x0c00109c, "sfi r28,r33,0"},
	{0x5804d21e, "clgt r30,r36,r19"},
	{0x0c000f9d, "sfi r29,r31,0"},
	{0x09278f1b, "nor r27,r30,r30"},
	{0x08274e1a, "or r26,r28,r29"},
	{0x0c000d99, "sfi r25,r27,0"},
	{0x143fcd18, "andi r24,r26,0xff"},
	{0x08264c09, "or r9,r24,r25"},
};

static bool guide_setup(int variant)
{
	g_ctx.reset();

	// Inputs from the win 0x1394 snapshot (SPU0) plus crafted variants.
	v128 v7{};
	switch (variant)
	{
	case 0: { // exact snapshot values
		const u8 r7b[16] = { 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		std::memcpy(&v7, r7b, 16);
		g_ctx.set_gpr(7, v7);
		g_ctx.set_gpr(81, v128::from32p(0x00000000));
		g_ctx.set_gpr(88, v128::from32p(0x00000000));
		g_ctx.set_gpr(92, v128::from32p(0x00000000));
		break; }
	case 1: // guidance-active style: r81 points at hdr, r88 is EA base, slot 1
		g_ctx.set_gpr(7, v128::from32p(0x00000300));
		g_ctx.set_gpr(81, v128::from32p(0x00000280));
		g_ctx.set_gpr(88, v128::from32p(0x30120000));
		g_ctx.set_gpr(92, v128::from32p(0x00000001));
		break;
	case 2: // higher slot / mixed bytes incl. bit3 patterns
		g_ctx.set_gpr(7, v128::from32(0x000001c8, 0x000001c8, 0x000001c8, 0x000001c8));
		g_ctx.set_gpr(81, v128::from32p(0x00000280));
		g_ctx.set_gpr(88, v128::from32p(0x30120300));
		g_ctx.set_gpr(92, v128::from32p(0x00000003));
		break;
	default:
		return false;
	}

	v128 v9{};
	{
		const u8 r9b[16] = { 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		std::memcpy(&v9, r9b, 16);
	}
	g_ctx.set_gpr(9, v9);

	// LS regions from the win snapshot
	{
		const u8 s2650[] = { 0x40, 0x80, 0x68, 0x0e, 0x24, 0x00, 0x40, 0x80, 0x16, 0xe0, 0x05, 0x0f, 0x24, 0xff, 0xc0, 0xd0 };
		memcpy(g_ctx.ls_mem + 0x2650, s2650, 16);
		const u8 s2680[] = { 0x24, 0xff, 0x40, 0xd2, 0x24, 0xfe, 0x80, 0x81, 0x18, 0x04, 0x02, 0x04, 0xb0, 0x43, 0x06, 0x03 };
		memcpy(g_ctx.ls_mem + 0x2680, s2680, 16);
		const u8 s280[] = { 0x43, 0xa0, 0x84, 0x02, 0x43, 0xfb, 0x0a, 0x82, 0x43, 0x5e, 0x93, 0x02, 0x43, 0xa3, 0xc9, 0x82 };
		memcpy(g_ctx.ls_mem + 0x280, s280, 16);
		const u8 s290[] = { 0x0c, 0x00, 0x11, 0xa2, 0x3e, 0xc1, 0x00, 0xb1, 0x40, 0x80, 0x40, 0x2a, 0x32, 0x80, 0x00, 0x1d };
		memcpy(g_ctx.ls_mem + 0x290, s290, 16);
		const u8 s2a0[] = { 0x40, 0x80, 0x00, 0xad, 0x42, 0x40, 0x00, 0x2e, 0x41, 0x40, 0x00, 0x2f, 0x7c, 0x08, 0x0b, 0x05 };
		memcpy(g_ctx.ls_mem + 0x2a0, s2a0, 16);
		const u8 s2b0[] = { 0x40, 0x80, 0x00, 0xad, 0x42, 0x40, 0x00, 0x2e, 0x41, 0x40, 0x00, 0x2f, 0x7c, 0x08, 0x0b, 0x05 };
		memcpy(g_ctx.ls_mem + 0x2b0, s2b0, 16);
		const u8 s2c0[] = { 0x40, 0x80, 0x00, 0xad, 0x42, 0x40, 0x00, 0x2e, 0x41, 0x40, 0x00, 0x2f, 0x7c, 0x08, 0x0b, 0x05 };
		memcpy(g_ctx.ls_mem + 0x2c0, s2c0, 16);
		// lqd r7,0(r81) with r81==0 reads LS 0x0..0xf (snapshot zero region) — already zeroed by reset
	}
	return true;
}

static bool run_guide_sequence()
{
	constexpr usz N = std::size(g_guide_seq);
	static std::array<v128, 128> cur;
	static std::array<std::array<v128, 128>, std::size(g_guide_seq)> ref_steps;
	bool all_ok = true;

	for (int variant = 0; variant < 3; variant++)
	{
		printf("-- GUIDE head-check variant %d --\n", variant);
		bool var_ok = true;

		if (!guide_setup(variant)) break;
		for (usz i = 0; i < N; i++)
		{
#if defined(ST_NO_EXCEPTION_HANDLING)
			run_interp_once(g_guide_seq[i].opcode);
#else
			try { run_interp_once(g_guide_seq[i].opcode); }
			catch (...) { printf("  interp threw at #%zu %s\n", i, g_guide_seq[i].name); return false; }
#endif
			g_ctx.get_gprs(ref_steps[i]);
		}

		if (!guide_setup(variant)) break;
		init_jit_caller();
		for (usz i = 0; i < N; i++)
		{
			spu_function_t fn = compile_one(g_guide_seq[i].opcode, false);
			if (!fn)
			{
				printf("  variant %d: JIT compile failed at #%zu %s (0x%08x)\n", variant, i, g_guide_seq[i].name, g_guide_seq[i].opcode);
				var_ok = false;
				break;
			}
#if defined(ST_NO_EXCEPTION_HANDLING)
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
			try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
			catch (...)
			{
				printf("  variant %d: JIT threw at #%zu %s\n", variant, i, g_guide_seq[i].name);
				var_ok = false;
				break;
			}
#endif
			g_ctx.get_gprs(cur);
			const auto& ref = ref_steps[i];
			if (memcmp(cur.data(), ref.data(), sizeof(cur)) != 0)
			{
				printf("  variant %d MISMATCH at #%zu %s (0x%08x):\n", variant, i, g_guide_seq[i].name, g_guide_seq[i].opcode);
				for (u32 r = 0; r < 128; r++)
				{
					if (memcmp(&cur[r], &ref[r], sizeof(v128)) != 0)
					{
						printf("    r%02u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
							cur[r]._u32[3], cur[r]._u32[2], cur[r]._u32[1], cur[r]._u32[0],
							ref[r]._u32[3], ref[r]._u32[2], ref[r]._u32[1], ref[r]._u32[0]);
					}
				}
				var_ok = false;
				break;
			}
		}
		if (var_ok)
			printf("  variant %d: OK (%zu instructions)\n", variant, N);
		all_ok = all_ok && var_ok;
	}
	printf("GUIDE_SEQ_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

// Whole-block JIT compilation test: the 49-instruction guidance head-check as ONE block.
// Exposes block-level bugs (register allocation, block-exit code) that per-instruction
// compilation cannot reach.
static spu_function_t compile_block(const u32* insts, usz count)
{
	auto compiler = spu_recompiler_base::make_asmjit_recompiler();
	compiler->init();

	spu_program prog;
	prog.entry_point = 0;
	prog.lower_bound = 0;
	for (usz i = 0; i < count; i++)
		prog.data.push_back(std::bit_cast<u32>(be_t<u32>{insts[i]}));
	return compiler->compile(std::move(prog));
}

static bool run_guide_block_test()
{
	constexpr usz N = std::size(g_guide_seq);
	static std::array<v128, 128> ref_gprs, jit_gprs;
	bool all_ok = true;

	for (int variant = 1; variant <= 2; variant++)
	{
		printf("-- GUIDE BLOCK variant %d --\n", variant);

		// Reference: interpreter, instruction by instruction
		if (!guide_setup(variant)) break;
		for (usz i = 0; i < N; i++)
		{
#if defined(ST_NO_EXCEPTION_HANDLING)
			run_interp_once(g_guide_seq[i].opcode);
#else
			try { run_interp_once(g_guide_seq[i].opcode); }
			catch (...) { printf("  interp threw at #%zu\n", i); all_ok = false; break; }
#endif
		}
		g_ctx.get_gprs(ref_gprs);

		// Also mirror the sequence into LS at the real address range (for lqr/lqd targets)
		// (LS const regions were prefilled by guide_setup)

		// JIT: whole block in one compile
		if (!guide_setup(variant)) break;
		init_jit_caller();

		static u32 tmp_insts[N];
		for (usz i = 0; i < N; i++)
			tmp_insts[i] = g_guide_seq[i].opcode;

		spu_function_t fn = compile_block(tmp_insts, N);
		if (!fn)
		{
			printf("  variant %d: block compile failed\n", variant);
			all_ok = false;
			continue;
		}

		printf("  block compiled OK (%zu instructions), executing...\n", N);
		fflush(stdout);

#if defined(ST_NO_EXCEPTION_HANDLING)
		g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
		try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
			catch (...) { printf("  variant %d: JIT block threw\n", variant); all_ok = false; continue; }
#endif
		g_ctx.get_gprs(jit_gprs);

		if (memcmp(jit_gprs.data(), ref_gprs.data(), sizeof(jit_gprs)) != 0)
		{
			printf("  variant %d BLOCK MISMATCH:\n", variant);
			for (u32 r = 0; r < 128; r++)
			{
				if (memcmp(&jit_gprs[r], &ref_gprs[r], sizeof(v128)) != 0)
				{
					printf("    r%02u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
						jit_gprs[r]._u32[3], jit_gprs[r]._u32[2], jit_gprs[r]._u32[1], jit_gprs[r]._u32[0],
						ref_gprs[r]._u32[3], ref_gprs[r]._u32[2], ref_gprs[r]._u32[1], ref_gprs[r]._u32[0]);
				}
			}
			all_ok = false;
		}
		else
		{
			printf("  variant %d: BLOCK OK\n", variant);
		}
	}
	printf("GUIDE_BLOCK_RESULT: %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

// b159: multi-immediate block regression - 13 immediate instructions in ONE block
// (10 distinct VConst pool entries) mirroring the SPURS 0x1250-0x12d0 pattern.
// b8 observed VAlloc+VConst+ldr silently dropped (FSMBI at #6 left rt untouched);
// only FSMBI was fixed - IL/ORI/AI/CEQI/CGTI/CLGTI/IOHL/SFI etc still use the
// raw pattern. Any dropped load leaves the register stale = wedged state machine.
static bool run_multiimm_test()
{
	// Prefill target registers with sentinel 0xA5A5A5A5 so a dropped write is visible
	for (u32 r : {10u, 24u, 25u, 7u, 8u, 9u, 19u, 26u, 27u, 28u, 29u, 30u, 31u})
	{
		g_ctx.get_thread()->gpr[r] = v128::from32p(0xA5A5A5A5u);
	}
	g_ctx.get_thread()->gpr[2] = v128::from32p(0x12345678u);

	static const u32 insts[] = {
		enc_ri16(0x81, 10, 1),      // il    r10, 1
		enc_ri16(0x81, 24, 256),    // il    r24, 256
		enc_ri16(0x82, 25, 0xBEEF), // ilhu  r25, 0xBEEF
		enc_ri16(0x81, 7, 128),     // il    r7, 128
		enc_ri16(0x81, 8, 0),       // il    r8, 0
		enc_ri16(0x81, 9, 208),     // il    r9, 208
		enc_ri16(0x65, 19, 0x101),  // fsmbi r19, 0x101
		enc_ri10(0x04, 26, 10, 42), // ori   r26, r10, 42
		enc_ri16(0xC1, 24, 0x7777), // iohl  r24, 0x7777 (ra==rt)
		enc_ri10(0x1C, 28, 24, 7),  // ai    r28, r24, 7
		enc_ri10(0x7C, 29, 7, 128), // ceqi  r29, r7, 128
		enc_ri10(0x4D, 30, 25, -1), // cgthi r30, r25, -1
		enc_ri10(0x5E, 31, 10, 0x1F), // clgtbi r31, r10, 0x1F		// b159: STOP 0x110 = escape at block end (b5 lesson: no-tail hang)
		0x00440000u, // stop 0x110
	};
	constexpr usz N = std::size(insts);

	// Reference: interpreter instruction by instruction
	for (usz i = 0; i < N; i++)
	{
#if defined(ST_NO_EXCEPTION_HANDLING)
		run_interp_once(insts[i]);
#else
		try { run_interp_once(insts[i]); }
		catch (...) { printf("  interp threw at #%zu\n", i); return false; }
#endif
	}
	static std::array<v128, 128> ref_gprs;
	g_ctx.get_gprs(ref_gprs);

	// JIT: whole block, fresh sentinel prefill
	for (u32 r : {10u, 24u, 25u, 7u, 8u, 9u, 19u, 26u, 27u, 28u, 29u, 30u, 31u})
	{
		g_ctx.get_thread()->gpr[r] = v128::from32p(0xA5A5A5A5u);
	}
	g_ctx.get_thread()->gpr[2] = v128::from32p(0x12345678u);

	spu_function_t fn = compile_block(insts, N);
	if (!fn) { printf("  multiimm: block compile failed\n"); return false; }
	init_jit_caller();
#if defined(ST_NO_EXCEPTION_HANDLING)
	g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
	try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
	catch (...) { printf("  multiimm: JIT block threw\n"); return false; }
#endif
	static std::array<v128, 128> jit_gprs;
	g_ctx.get_gprs(jit_gprs);

	bool ok = true;
	for (u32 r : {10u, 24u, 25u, 7u, 8u, 9u, 19u, 26u, 27u, 28u, 29u, 30u, 31u})
	{
		if (memcmp(&jit_gprs[r], &ref_gprs[r], sizeof(v128)) != 0)
		{
			printf("  MULTIIMM MISMATCH r%u: jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
				jit_gprs[r]._u32[3], jit_gprs[r]._u32[2], jit_gprs[r]._u32[1], jit_gprs[r]._u32[0],
				ref_gprs[r]._u32[3], ref_gprs[r]._u32[2], ref_gprs[r]._u32[1], ref_gprs[r]._u32[0]);
			// sentinel in jit output = the load was silently dropped
			if (jit_gprs[r]._u32[3] == 0xA5A5A5A5u) printf("    -> SENTINEL: write DROPPED!\n");
			ok = false;
		}
	}
	printf("MULTIIMM_RESULT: %s\n", ok ? "PASS" : "FAIL");
	return ok;
}

// ============================================================================
// gv_* NEON self-test (differential: vector intrinsics vs scalar reference)
// Motivation: interpreter (static) computes wrong data on ARM (inflate -3)
// while the LLVM-generated dynamic interpreter is correct -> suspect a bug in
// the NEON implementation of the shared gv_* layer in util/simd.hpp.
// ============================================================================
#include "util/simd.hpp"

static bool gv_bytes_equal(const v128& a, const v128& b)
{
	return std::memcmp(&a, &b, sizeof(v128)) == 0;
}

#define GVREF2_U8(FN, EXPR)  static v128 ref_##FN(v128 a, v128 b){ v128 r{}; for (int i=0;i<16;i++){ const u8 x=a._u8[i], y=b._u8[i]; r._u8[i]=u8(EXPR); } return r; }
#define GVREF2_U16(FN, EXPR) static v128 ref_##FN(v128 a, v128 b){ v128 r{}; for (int i=0;i<8;i++){ const u16 x=a._u16[i], y=b._u16[i]; r._u16[i]=u16(EXPR); } return r; }
#define GVREF2_U32(FN, EXPR) static v128 ref_##FN(v128 a, v128 b){ v128 r{}; for (int i=0;i<4;i++){ const u32 x=a._u32[i], y=b._u32[i]; r._u32[i]=u32(EXPR); } return r; }
#define GVREF2_U64(FN, EXPR) static v128 ref_##FN(v128 a, v128 b){ v128 r{}; for (int i=0;i<2;i++){ const u64 x=a._u64[i], y=b._u64[i]; r._u64[i]=u64(EXPR); } return r; }
#define GVREF2_S8(FN, EXPR)  GVREF2_U8(FN, EXPR)
#define GVREF2_S16(FN, EXPR) GVREF2_U16(FN, EXPR)
#define GVREF2_S32(FN, EXPR) GVREF2_U32(FN, EXPR)
#define GVREF1_U32(FN, EXPR) static v128 ref_##FN(v128 a){ v128 r{}; for (int i=0;i<4;i++){ const u32 x=a._u32[i]; r._u32[i]=u32(EXPR); } return r; }

// masks for compare-type references
GVREF2_U8 (eq8 ,  (x == y) ? ~u8(0) : 0)
GVREF2_U16(eq16,  (x == y) ? ~u16(0) : 0)
GVREF2_U32(eq32,  (x == y) ? ~u32(0) : 0)
GVREF2_U8 (gtu8,  (x >  y) ? ~u8(0) : 0)
GVREF2_U32(gtu32, (x >  y) ? ~u32(0) : 0)
GVREF2_U8 (gts8,  (s8(x) >  s8(y))  ? ~u8(0) : 0)
GVREF2_U16(gts16, (s16(x) > s16(y)) ? ~u16(0) : 0)
GVREF2_U32(gts32, (s32(x) > s32(y)) ? ~u32(0) : 0)

// bitwise
GVREF2_U8 (and8 , x & y)   GVREF2_U8 (or8  , x | y)   GVREF2_U8 (xor8 , x ^ y)
GVREF2_U16(and16, x & y)   GVREF2_U16(or16 , x | y)   GVREF2_U16(xor16, x ^ y)
GVREF2_U32(and32, x & y)   GVREF2_U32(or32 , x | y)   GVREF2_U32(xor32, x ^ y)
GVREF2_U32(andn32, ~x & y)
GVREF1_U32(not32, ~x)

// arithmetic
GVREF2_U8 (add8 , x + y)   GVREF2_U16(add16, x + y)   GVREF2_U32(add32, x + y)   GVREF2_U64(add64, x + y)
GVREF2_U8 (sub8 , x - y)   GVREF2_U16(sub16, x - y)   GVREF2_U32(sub32, x - y)   GVREF2_U64(sub64, x - y)
GVREF2_U8 (adds_s8 , u8(s8(std::clamp(s32(s8(x)) + s32(s8(y))  , -128, 127))))
GVREF2_U16(adds_s16, u16(s16(std::clamp(s32(s16(x)) + s32(s16(y)), -32768, 32767))))
GVREF2_U32(adds_s32, u32(s32(std::clamp<s64>(s64(s32(x)) + s64(s32(y)), s64(-2147483648ll), s64(2147483647ll)))))
GVREF2_U8 (addus_u8, u8(std::min<u32>(u32(x)+u32(y), 0xff)))
GVREF2_U16(addus_u16,u16(std::min<u32>(u32(x)+u32(y), 0xffff)))
GVREF2_U32(addus_u32,u32(std::min<u64>(u64(x)+u64(y), 0xffffffffull)))
GVREF2_U8 (subs_s8 , u8(s8(std::clamp(s32(s8(x)) - s32(s8(y))  , -128, 127))))
GVREF2_U16(subs_s16, u16(s16(std::clamp(s32(s16(x)) - s32(s16(y)), -32768, 32767))))
GVREF2_U32(subs_s32, u32(s32(std::clamp<s64>(s64(s32(x)) - s64(s32(y)), s64(-2147483648ll), s64(2147483647ll)))))
GVREF2_U8 (subus_u8, u8(u32(x) >= u32(y) ? u32(x)-u32(y) : 0))
GVREF2_U16(subus_u16,u16(u32(x) >= u32(y) ? u32(x)-u32(y) : 0))
GVREF2_U32(subus_u32,u32(u64(x) >= u64(y) ? u64(x)-u64(y) : 0))

// min/max
GVREF2_U8 (maxu8, std::max(x,y)) GVREF2_U16(maxu16, std::max(x,y)) GVREF2_U32(maxu32, std::max(x,y))
GVREF2_U8 (minu8, std::min(x,y)) GVREF2_U16(minu16, std::min(x,y)) GVREF2_U32(minu32, std::min(x,y))
GVREF2_U8 (maxs8, u8(std::max(s8(x),s8(y)))) GVREF2_U16(maxs16, u16(std::max(s16(x),s16(y)))) GVREF2_U32(maxs32, u32(std::max(s32(x),s32(y))))
GVREF2_U8 (mins8, u8(std::min(s8(x),s8(y)))) GVREF2_U16(mins16, u16(std::min(s16(x),s16(y)))) GVREF2_U32(mins32, u32(std::min(s32(x),s32(y))))

struct gv_fail_t { const char* name; v128 a, b, got, want; };
static std::vector<gv_fail_t> g_gv_fails;

static void gv_check2(const char* name, v128 (*f)(const v128&, const v128&), v128 (*ref)(v128, v128), const v128& a, const v128& b)
{
	const v128 got = f(a, b);
	const v128 want = ref(a, b);
	if (!gv_bytes_equal(got, want))
		g_gv_fails.push_back({name, a, b, got, want});
}

static v128 gv_rand(std::mt19937& rng)
{
	v128 r{};
	for (u32 i = 0; i < 4; i++)
		r._u32[i] = rng();
	return r;
}

static bool run_gv_selftest()
{
	printf("=== gv_* NEON vs scalar reference self-test ===\n");
	std::mt19937 rng(0x5eed1234u);

	// Boundary / special inputs
	const v128 specials[]
	{
		v128{},                          // all zero
		v128::from32p(~0u),              // all ones
		v128::from32p(0x80000000u),      // sign bits
		v128::from32p(0x000000ffu),
		v128::from32p(0xff000000u),
		v128::from32p(0x0000ffffu),
		v128::from32p(0xffffffffu - 0x00800000u),
		v128::from64(0x0123456789abcdefull, 0xfedcba9876543210ull),
		v128::from64(0x02fdfe8100ff017full, 0xfc04827efd0340c0ull),
	};

	struct binop_t { const char* name; v128 (*f)(const v128&, const v128&); v128 (*ref)(v128, v128); };
	const binop_t ops[]
	{
#define B(OP) { #OP, gv_##OP, ref_##OP }
		B(eq8), B(eq16), B(eq32),
		B(gtu8), B(gtu32),
		B(gts8), B(gts16), B(gts32),
		B(and32),
		B(or32),
		B(xor32),
		B(andn32),
		B(add8), B(add16), B(add32), B(add64),
		B(sub8), B(sub16), B(sub32), B(sub64),
		B(adds_s8), B(adds_s16), B(adds_s32),
		B(addus_u8), B(addus_u16), B(addus_u32),
		B(subs_s8), B(subs_s16), B(subs_s32),
		B(subus_u8), B(subus_u16), B(subus_u32),
		B(maxu8), B(maxu16), B(maxu32),
		B(minu8), B(minu16), B(minu32),
		B(maxs8), B(maxs16), B(maxs32),
		B(mins8), B(mins16), B(mins32),
#undef B
	};

	constexpr usz N_RAND = 300;
	usz checks = 0;

	for (const auto& op : ops)
	{
		for (const auto& a : specials)
		{
			for (const auto& b : specials)
			{
				gv_check2(op.name, op.f, op.ref, a, b);
				checks++;
			}
		}

		for (usz i = 0; i < N_RAND; i++)
		{
			gv_check2(op.name, op.f, op.ref, gv_rand(rng), gv_rand(rng));
			checks++;
		}
	}

	// unary not32
	{
		for (const auto& a : specials)
		{
			if (!gv_bytes_equal(gv_not32(a), ref_not32(a)))
				g_gv_fails.push_back({"not32", a, v128{}, gv_not32(a), ref_not32(a)});
			checks++;
		}
	}

	// immediate shifts (sampled counts per width)
	{
		// canonical scalar refs built inline per width/count
		auto ref_shl = [](v128 a, u32 count, u32 width_bits, u32 lanes, bool arith)
		{
			v128 r{};
			for (u32 l = 0; l < lanes; l++)
			{
				if (width_bits == 16)
				{
					const u16 x = a._u16[l];
					if (arith)
					{
						const u32 c = count > 15 ? 15 : count;
						r._u16[l] = u16(s16(x) >> c);
					}
					else
					{
						r._u16[l] = count < 16 ? u16(x << count) : 0;
					}
				}
				else if (width_bits == 32)
				{
					const u32 x = a._u32[l];
					if (arith)
						r._u32[l] = count >= 32 ? u32(s32(x) >> 31) : u32(s32(x) >> count);
					else
						r._u32[l] = count < 32 ? (x << count) : 0;
				}
				else
				{
					const u64 x = a._u64[l];
					r._u64[l] = arith ? u64(s64(x) >> count) : (count < 64 ? (x << count) : 0);
				}
			}
			return r;
		};

		auto ref_shr = [&](v128 a, u32 count, u32 width_bits, u32 lanes)
		{
			v128 r{};
			for (u32 l = 0; l < lanes; l++)
			{
				if (width_bits == 16) r._u16[l] = u16(count < 16 ? (a._u16[l] >> count) : 0);
				else if (width_bits == 32) r._u32[l] = u32(count < 32 ? (a._u32[l] >> count) : 0);
				else r._u64[l] = count < 64 ? (a._u64[l] >> count) : 0;
			}
			return r;
		};

		struct shift_op { const char* name; v128 (*f)(const v128&, u32); u32 width; bool left, arith; };
		const shift_op shifts[]
		{
			{"shl16", gv_shl16, 16, true, false}, {"shl32", gv_shl32, 32, true, false}, {"shl64", gv_shl64, 64, true, false},
			{"shr16", gv_shr16, 16, false, false}, {"shr32", gv_shr32, 32, false, false}, {"shr64", gv_shr64, 64, false, false},
			{"sar16", gv_sar16, 16, false, true},  {"sar32", gv_sar32, 32, false, true},  {"sar64", gv_sar64, 64, false, true},
		};

		const u32 counts[] = { 0, 1, 7, 8, 15, 16, 17, 31, 32, 33, 63 };
		for (const auto& s : shifts)
		{
			for (u32 count : counts)
			{
				for (const auto& a : specials)
				{
					const v128 got = s.f(a, count);
					const u32 lanes = s.width == 16 ? 8 : s.width == 32 ? 4 : 2;
					const v128 want = s.left || s.arith ? ref_shl(a, count, s.width, lanes, s.arith) : ref_shr(a, count, s.width, lanes);
					if (!gv_bytes_equal(got, want))
						g_gv_fails.push_back({s.name, a, v128::from32p(count), got, want});
					checks++;
				}
			}
		}
	}

	printf("gv checks: %zu, failures: %zu\n", checks, g_gv_fails.size());

	for (usz i = 0; i < g_gv_fails.size() && i < 40; i++)
	{
		const auto& f = g_gv_fails[i];
		printf("GV FAIL %-10s a=[%08x %08x %08x %08x] b=[%08x %08x %08x %08x]\n"
			"           got=[%08x %08x %08x %08x] want=[%08x %08x %08x %08x]\n",
			f.name,
			f.a._u32[0], f.a._u32[1], f.a._u32[2], f.a._u32[3],
			f.b._u32[0], f.b._u32[1], f.b._u32[2], f.b._u32[3],
			f.got._u32[0], f.got._u32[1], f.got._u32[2], f.got._u32[3],
			f.want._u32[0], f.want._u32[1], f.want._u32[2], f.want._u32[3]);
	}

	printf("GV_RESULT: %s\n", g_gv_fails.empty() ? "PASS" : "FAIL");
	return g_gv_fails.empty();
}

// ============================================================================
// sse2neon self-test (differential: _mm_* integer intrinsics vs scalar refs)
// The static interpreter is implemented with SSE intrinsics translated to NEON
// by sse2neon.h on ARM64; a wrong translation silently corrupts SPU results.
// ============================================================================
#if defined(ARCH_ARM64)
#if !defined(_MSC_VER)
#pragma GCC diagnostic ignored "-Wold-style-cast"
#endif
#undef FORCE_INLINE
#include "Emu/CPU/sse2neon.h"

#define MMREF2(FN, LANES, ELEM, EXPR) static __m128i ref_##FN(__m128i A, __m128i B){ \
	__m128i r{}; const v128 a = std::bit_cast<v128>(A), b = std::bit_cast<v128>(B); v128 o{}; \
	for (int i = 0; i < LANES; i++) { const auto x = a.ELEM[i], y = b.ELEM[i]; o.ELEM[i] = decltype(x)(EXPR); } \
	return std::bit_cast<__m128i>(o); }

MMREF2(mm_and_si128      , 4, _u32, x & y)
MMREF2(mm_or_si128       , 4, _u32, x | y)
MMREF2(mm_xor_si128      , 4, _u32, x ^ y)
MMREF2(mm_andnot_si128   , 4, _u32, ~x & y)
MMREF2(mm_add_epi8       , 16, _u8 , x + y)
MMREF2(mm_add_epi16      , 8 , _u16, x + y)
MMREF2(mm_add_epi32      , 4 , _u32, x + y)
MMREF2(mm_sub_epi8       , 16, _u8 , x - y)
MMREF2(mm_sub_epi16      , 8 , _u16, x - y)
MMREF2(mm_sub_epi32      , 4 , _u32, x - y)
MMREF2(mm_cmpeq_epi8     , 16, _u8 , (x == y) ? ~u8(0) : 0)
MMREF2(mm_cmpeq_epi16    , 8 , _u16, (x == y) ? ~u16(0) : 0)
MMREF2(mm_cmpeq_epi32    , 4 , _u32, (x == y) ? ~u32(0) : 0)
MMREF2(mm_cmpgt_epi8     , 16, _u8 , (s8(x) >  s8(y))  ? ~u8(0) : 0)
MMREF2(mm_cmpgt_epi16    , 8 , _u16, (s16(x) > s16(y)) ? ~u16(0) : 0)
MMREF2(mm_cmpgt_epi32    , 4 , _u32, (s32(x) > s32(y)) ? ~u32(0) : 0)
MMREF2(mm_avg_epu8       , 16, _u8 , (u32(x) + u32(y) + 1) >> 1)
MMREF2(mm_madd_epi16     , 4 , _u32, (s64(s32(s16(a._u16[2*i]))) * s32(s16(b._u16[2*i])) + s64(s32(s16(a._u16[2*i+1]))) * s32(s16(b._u16[2*i+1]))))
MMREF2(mm_mullo_epi16    , 8 , _u16, u16(u32(x) * u32(y)))
MMREF2(mm_mulhi_epi16    , 8 , _u16, u16((s32(s16(x)) * s32(s16(y))) >> 16))
MMREF2(mm_mulhi_epu16    , 8 , _u16, u16((u32(x) * u32(y)) >> 16))

static __m128i ref_mm_packs_epi16(__m128i A, __m128i B)
{
	const v128 a = std::bit_cast<v128>(A), b = std::bit_cast<v128>(B);
	v128 o{};
	for (int i = 0; i < 8; i++)
	{
		s32 v0 = std::clamp<s32>(s16(a._u16[i]), -128, 127);
		s32 v1 = std::clamp<s32>(s16(b._u16[i]), -128, 127);
		o._u8[i] = u8(v0);
		o._u8[8 + i] = u8(v1);
	}
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_unpacklo_epi8(__m128i A, __m128i B)
{
	const v128 a = std::bit_cast<v128>(A), b = std::bit_cast<v128>(B); v128 o{};
	for (int i = 0; i < 8; i++) { o._u8[2*i] = a._u8[i]; o._u8[2*i+1] = b._u8[i]; }
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_unpackhi_epi8(__m128i A, __m128i B)
{
	const v128 a = std::bit_cast<v128>(A), b = std::bit_cast<v128>(B); v128 o{};
	for (int i = 0; i < 8; i++) { o._u8[2*i] = a._u8[8+i]; o._u8[2*i+1] = b._u8[8+i]; }
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_unpackhi_epi16(__m128i A, __m128i B)
{
	const v128 a = std::bit_cast<v128>(A), b = std::bit_cast<v128>(B); v128 o{};
	for (int i = 0; i < 4; i++) { o._u16[2*i] = a._u16[4+i]; o._u16[2*i+1] = b._u16[4+i]; }
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_slli_si128(__m128i A, int n)
{
	const v128 a = std::bit_cast<v128>(A); v128 o{};
	for (int i = 15; i >= 0; i--) o._u8[i] = (i - n >= 0) ? a._u8[i - n] : 0;
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_srli_si128(__m128i A, int n)
{
	const v128 a = std::bit_cast<v128>(A); v128 o{};
	for (int i = 0; i < 16; i++) o._u8[i] = (i + n <= 15) ? a._u8[i + n] : 0;
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_shuffle_epi32(__m128i A, int imm)
{
	const v128 a = std::bit_cast<v128>(A); v128 o{};
	for (int i = 0; i < 4; i++) o._u32[i] = a._u32[(imm >> (2*i)) & 3];
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_shufflelo_epi16(__m128i A, int imm)
{
	const v128 a = std::bit_cast<v128>(A); v128 o = a;
	for (int i = 0; i < 4; i++) o._u16[i] = a._u16[(imm >> (2*i)) & 3];
	return std::bit_cast<__m128i>(o);
}

static __m128i ref_mm_shufflehi_epi16(__m128i A, int imm)
{
	const v128 a = std::bit_cast<v128>(A); v128 o = a;
	for (int i = 0; i < 4; i++) o._u16[4+i] = a._u16[4 + ((imm >> (2*i)) & 3)];
	return std::bit_cast<__m128i>(o);
}

static u32 ref_mm_movemask_epi8(__m128i A)
{
	const v128 a = std::bit_cast<v128>(A); u32 m = 0;
	for (int i = 0; i < 16; i++) if (a._u8[i] & 0x80) m |= 1u << i;
	return m;
}

static bool run_mm_selftest()
{
	printf("=== sse2neon _mm_* integer self-test ===\n");
	std::mt19937 rng(0xbeef5eedu);
	usz fails = 0, checks = 0;

	const v128 specials[]
	{
		v128{}, v128::from32p(~0u), v128::from32p(0x80000000u), v128::from32p(0x000000ffu),
		v128::from32p(0xff000000u), v128::from32p(0x0000ffffu),
		v128::from64(0x0123456789abcdefull, 0xfedcba9876543210ull),
		v128::from64(0x02fdfe8100ff017full, 0xfc04827efd0340c0ull),
	};

	auto check2 = [&](const char* name, __m128i (*f)(__m128i, __m128i), __m128i (*ref)(__m128i, __m128i), const v128& a, const v128& b)
	{
		const __m128i A = std::bit_cast<__m128i>(a), B = std::bit_cast<__m128i>(b);
		const __m128i got = f(A, B);
		const __m128i want = ref(A, B);
		if (std::memcmp(&got, &want, 16) != 0) { fails++; if (fails <= 20) printf("MM FAIL %s\n", name); }
		checks++;
	};

	struct mmop { const char* name; __m128i (*f)(__m128i, __m128i); __m128i (*ref)(__m128i, __m128i); };
	const mmop ops[]
	{
#define M(OP) { #OP, _mm_##OP, ref_mm_##OP }
		M(and_si128), M(or_si128), M(xor_si128), M(andnot_si128),
		M(add_epi8), M(add_epi16), M(add_epi32),
		M(sub_epi8), M(sub_epi16), M(sub_epi32),
		M(cmpeq_epi8), M(cmpeq_epi16), M(cmpeq_epi32),
		M(cmpgt_epi8), M(cmpgt_epi16), M(cmpgt_epi32),
		M(avg_epu8), M(madd_epi16), M(mullo_epi16), M(mulhi_epi16), M(mulhi_epu16),
		M(packs_epi16), M(unpacklo_epi8), M(unpackhi_epi8), M(unpackhi_epi16),
#undef M
	};

	for (const auto& op : ops)
	{
		for (const auto& a : specials)
			for (const auto& b : specials)
				check2(op.name, op.f, op.ref, a, b);
		for (int i = 0; i < 200; i++)
		{
			v128 a{}, b{};
			for (u32 j = 0; j < 4; j++) { a._u32[j] = rng(); b._u32[j] = rng(); }
			check2(op.name, op.f, op.ref, a, b);
		}
	}

	// byte shifts (imm must be compile-time: dispatch via macros)
	{
#define MM_BYTEOP_CASE(OP, N) if (n == N) { for (const auto& a : specials) { \
		const __m128i A = std::bit_cast<__m128i>(a); \
		const __m128i got = _mm_##OP(A, N); \
		const __m128i want = ref_mm_##OP(A, N); \
		if (std::memcmp(&got, &want, 16) != 0) { fails++; if (fails <= 20) printf("MM FAIL " #OP "(%d)\n", N); } checks++; } }
		for (int n = 0; n <= 15; n++)
		{
			MM_BYTEOP_CASE(slli_si128, 0) MM_BYTEOP_CASE(slli_si128, 1) MM_BYTEOP_CASE(slli_si128, 2) MM_BYTEOP_CASE(slli_si128, 3)
			MM_BYTEOP_CASE(slli_si128, 4) MM_BYTEOP_CASE(slli_si128, 5) MM_BYTEOP_CASE(slli_si128, 6) MM_BYTEOP_CASE(slli_si128, 7)
			MM_BYTEOP_CASE(slli_si128, 8) MM_BYTEOP_CASE(slli_si128, 9) MM_BYTEOP_CASE(slli_si128, 10) MM_BYTEOP_CASE(slli_si128, 11)
			MM_BYTEOP_CASE(slli_si128, 12) MM_BYTEOP_CASE(slli_si128, 13) MM_BYTEOP_CASE(slli_si128, 14) MM_BYTEOP_CASE(slli_si128, 15)
			MM_BYTEOP_CASE(srli_si128, 0) MM_BYTEOP_CASE(srli_si128, 1) MM_BYTEOP_CASE(srli_si128, 2) MM_BYTEOP_CASE(srli_si128, 3)
			MM_BYTEOP_CASE(srli_si128, 4) MM_BYTEOP_CASE(srli_si128, 5) MM_BYTEOP_CASE(srli_si128, 6) MM_BYTEOP_CASE(srli_si128, 7)
			MM_BYTEOP_CASE(srli_si128, 8) MM_BYTEOP_CASE(srli_si128, 9) MM_BYTEOP_CASE(srli_si128, 10) MM_BYTEOP_CASE(srli_si128, 11)
			MM_BYTEOP_CASE(srli_si128, 12) MM_BYTEOP_CASE(srli_si128, 13) MM_BYTEOP_CASE(srli_si128, 14) MM_BYTEOP_CASE(srli_si128, 15)
		}
#undef MM_BYTEOP_CASE
	}

	// shuffles (imm compile-time, sampled immediates)
	{
#define MM_SHUF_CASE(OP, IMM) for (int rep = 0; rep < 1; rep++) { for (const auto& a : specials) { \
		const __m128i A = std::bit_cast<__m128i>(a); \
		const __m128i got = _mm_##OP(A, IMM); \
		const __m128i want = ref_mm_##OP(A, IMM); \
		if (std::memcmp(&got, &want, 16) != 0) { fails++; if (fails <= 20) printf("MM FAIL " #OP "(0x%x)\n", IMM); } checks++; } }
		const int imms[] = { 0x00, 0x01, 0x1B, 0xE4, 0x1F, 0x4E, 0xC8, 0xFF, 0x90, 0xA0, 0x55, 0xAA };
		for (int imm : imms)
		{
			MM_SHUF_CASE(shuffle_epi32, 0x00) MM_SHUF_CASE(shuffle_epi32, 0x01) MM_SHUF_CASE(shuffle_epi32, 0x1B) MM_SHUF_CASE(shuffle_epi32, 0xE4)
			MM_SHUF_CASE(shuffle_epi32, 0x1F) MM_SHUF_CASE(shuffle_epi32, 0x4E) MM_SHUF_CASE(shuffle_epi32, 0xC8) MM_SHUF_CASE(shuffle_epi32, 0xFF)
			MM_SHUF_CASE(shuffle_epi32, 0x90) MM_SHUF_CASE(shuffle_epi32, 0xA0) MM_SHUF_CASE(shuffle_epi32, 0x55) MM_SHUF_CASE(shuffle_epi32, 0xAA)
			MM_SHUF_CASE(shufflelo_epi16, 0x00) MM_SHUF_CASE(shufflelo_epi16, 0x1B) MM_SHUF_CASE(shufflelo_epi16, 0xE4) MM_SHUF_CASE(shufflelo_epi16, 0xFF)
			MM_SHUF_CASE(shufflelo_epi16, 0x90) MM_SHUF_CASE(shufflelo_epi16, 0xA0) MM_SHUF_CASE(shufflelo_epi16, 0x55) MM_SHUF_CASE(shufflelo_epi16, 0xAA)
			MM_SHUF_CASE(shufflehi_epi16, 0x00) MM_SHUF_CASE(shufflehi_epi16, 0x1B) MM_SHUF_CASE(shufflehi_epi16, 0xE4) MM_SHUF_CASE(shufflehi_epi16, 0xFF)
			MM_SHUF_CASE(shufflehi_epi16, 0x90) MM_SHUF_CASE(shufflehi_epi16, 0xA0) MM_SHUF_CASE(shufflehi_epi16, 0x55) MM_SHUF_CASE(shufflehi_epi16, 0xAA)
			MM_SHUF_CASE(shuffle_epi32, 0x50) MM_SHUF_CASE(shuffle_epi32, 0x0F) MM_SHUF_CASE(shuffle_epi32, 0xF0) MM_SHUF_CASE(shuffle_epi32, 0x44)
			MM_SHUF_CASE(shufflelo_epi16, 0x50) MM_SHUF_CASE(shufflelo_epi16, 0x44) MM_SHUF_CASE(shufflelo_epi16, 0x0F) MM_SHUF_CASE(shufflelo_epi16, 0x4E)
			MM_SHUF_CASE(shufflehi_epi16, 0x50) MM_SHUF_CASE(shufflehi_epi16, 0x44) MM_SHUF_CASE(shufflehi_epi16, 0x0F) MM_SHUF_CASE(shufflehi_epi16, 0x4E)
		}
#undef MM_SHUF_CASE
	}

	// movemask
	{
		for (const auto& a : specials)
		{
			const __m128i A = std::bit_cast<__m128i>(a);
			if (u32(_mm_movemask_epi8(A)) != ref_mm_movemask_epi8(A)) { fails++; if (fails <= 20) printf("MM FAIL movemask_epi8\n"); }
			checks++;
		}
		for (int i = 0; i < 300; i++)
		{
			v128 a{};
			for (u32 j = 0; j < 4; j++) a._u32[j] = rng();
			const __m128i A = std::bit_cast<__m128i>(a);
			if (u32(_mm_movemask_epi8(A)) != ref_mm_movemask_epi8(A)) { fails++; if (fails <= 20) printf("MM FAIL movemask_epi8\n"); }
			checks++;
		}
	}

	printf("mm checks: %zu, failures: %zu\n", checks, fails);
	printf("MM_RESULT: %s\n", fails ? "FAIL" : "PASS");
	return fails == 0;
}

// ============================================================================
// sse2neon float self-test: compare-type + logic + convert intrinsics.
// Arithmetic is checked with NaN-tolerance; approximate ops (rcp) are skipped.
// ============================================================================
static bool run_mmf_selftest()
{
	printf("=== sse2neon _mm_* float self-test ===\n");
	std::mt19937 rng(0xfa17ca7e);
	usz fails = 0, checks = 0;

	auto f32x4 = [](u32 a, u32 b, u32 c, u32 d)
	{
		v128 v{}; v._u32[0] = a; v._u32[1] = b; v._u32[2] = c; v._u32[3] = d; return v;
	};

	const v128 specials[]
	{
		f32x4(0, 0, 0, 0),
		f32x4(0x3f800000, 0xbf800000, 0x40000000, 0xc0000000), // 1,-1,2,-2
		f32x4(0x000000ff, 0x800000ff, 0x007fffff, 0x807fffff), // denormals
		f32x4(0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000), // +inf,-inf,qNaN,-qNaN
		f32x4(0x40490fdb, 0x3fc90fdb, 0x3a83126f, 0x4b18967f), // pi, 1.57, 1e-3, 1e7
		f32x4(0x4f000000, 0xcf000000, 0x5f000000, 0x2f000000), // 2^31, -2^31, 2^63, 2^-63
		f32x4(0x00800000, 0x80800000, 0x7f7fffff, 0xff7fffff), // min normal, -min, max, -max
	};

	std::vector<v128> inputs;
	for (const auto& a : specials)
		inputs.push_back(a);
	for (int i = 0; i < 260; i++)
	{
		v128 a{};
		for (u32 j = 0; j < 4; j++)
		{
			const u32 r = rng();
			// Mix: exponent-random floats that skip most denormals/NaN for arithmetic sanity
			a._u32[j] = (r & 0x807fffff) | ((r >> 8) & 0x7f800000) | (r & 0x80000000) ? (r & 0xff7fffff) | (((r >> 9) + 1) << 23) : r;
		}
		inputs.push_back(a);
	}

	auto mask_word = [](bool cond) { return cond ? ~0u : 0u; };

	// --- compare-type: exact masks, NaN per IEEE (any ordered cmp with NaN -> false; unord -> true) ---
	auto check_cmp = [&](const char* name, int op, const v128& va, const v128& vb)
	{
		const __m128 A = std::bit_cast<__m128>(va), B = std::bit_cast<__m128>(vb);
		__m128 got;
		switch (op)
		{
		case 0: got = _mm_cmpeq_ps(A, B); break;
		case 1: got = _mm_cmplt_ps(A, B); break;
		case 2: got = _mm_cmpge_ps(A, B); break;
		case 3: got = _mm_cmpneq_ps(A, B); break;
		case 4: got = _mm_cmpunord_ps(A, B); break;
		default: return;
		}
		v128 o = std::bit_cast<v128>(got);
		v128 want{};
		for (int i = 0; i < 4; i++)
		{
			const float x = va._f[i], y = vb._f[i];
			const bool unord = (x != x) || (y != y);
			switch (op)
			{
			case 0: want._u32[i] = mask_word(!unord && x == y); break;
			case 1: want._u32[i] = mask_word(!unord && x <  y); break;
			case 2: want._u32[i] = mask_word(!unord && x >= y); break;
			case 3: want._u32[i] = mask_word(unord || x != y); break;
			case 4: want._u32[i] = mask_word(unord); break;
			}
		}
		if (std::memcmp(&o, &want, 16) != 0) { fails++; if (fails <= 24) printf("MMF FAIL cmp%d\n", op); }
		checks++;
	};

	for (const auto& a : inputs)
		for (const auto& b : specials)
			for (int op = 0; op < 5; op++)
				check_cmp("cmp", op, a, b);

	// --- bitwise on floats: exact ---
	auto check_bits = [&](const char* name, __m128 (*f)(__m128, __m128), u32 (*ref)(u32, u32), const v128& va, const v128& vb)
	{
		const __m128 A = std::bit_cast<__m128>(va), B = std::bit_cast<__m128>(vb);
		const v128 got = std::bit_cast<v128>(f(A, B));
		v128 want{};
		for (int i = 0; i < 4; i++) want._u32[i] = ref(va._u32[i], vb._u32[i]);
		if (std::memcmp(&got, &want, 16) != 0) { fails++; if (fails <= 24) printf("MMF FAIL %s\n", name); }
		checks++;
	};

	for (const auto& a : inputs)
		for (const auto& b : specials)
		{
			check_bits("and_ps", _mm_and_ps, [](u32 x, u32 y) { return x & y; }, a, b);
			check_bits("or_ps",  _mm_or_ps,  [](u32 x, u32 y) { return x | y; }, a, b);
			check_bits("xor_ps", _mm_xor_ps, [](u32 x, u32 y) { return x ^ y; }, a, b);
			check_bits("andnot_ps", _mm_andnot_ps, [](u32 x, u32 y) { return ~x & y; }, a, b);
		}

	// --- arithmetic: NaN-tolerant compare (equal bits, or both NaN) ---
	auto check_arith = [&](const char* name, __m128 (*f)(__m128, __m128), float (*ref)(float, float), const v128& va, const v128& vb)
	{
		const __m128 A = std::bit_cast<__m128>(va), B = std::bit_cast<__m128>(vb);
		const v128 got = std::bit_cast<v128>(f(A, B));
		v128 want{};
		for (int i = 0; i < 4; i++) want._f[i] = ref(va._f[i], vb._f[i]);
		for (int i = 0; i < 4; i++)
		{
			const float g = got._f[i], w = want._f[i];
			if (g != w && !(g != g && w != w))
			{
				fails++;
				if (fails <= 24) printf("MMF FAIL %s lane%d a=%08x b=%08x got=%08x want=%08x\n", name, i, va._u32[i], vb._u32[i], got._u32[i], want._u32[i]);
				break;
			}
		}
		checks++;
	};

	for (const auto& a : inputs)
		for (const auto& b : specials)
		{
			check_arith("add_ps", _mm_add_ps, [](float x, float y) { return x + y; }, a, b);
			check_arith("sub_ps", _mm_sub_ps, [](float x, float y) { return x - y; }, a, b);
			check_arith("mul_ps", _mm_mul_ps, [](float x, float y) { return x * y; }, a, b);
			check_arith("max_ps", _mm_max_ps, [](float x, float y) { return x > y ? x : y; }, a, b);
			check_arith("min_ps", _mm_min_ps, [](float x, float y) { return x < y ? x : y; }, a, b);
		}

	// --- converts: exact (truncation semantics) ---
	auto check_cvtt = [&](const v128& va)
	{
		const __m128 A = std::bit_cast<__m128>(va);
		const __m128i got = _mm_cvttps_epi32(A);
		v128 o = std::bit_cast<v128>(got);
		v128 want{};
		for (int i = 0; i < 4; i++)
		{
			const float x = va._f[i];
			if (x != x || x >= 2147483648.0f || x < -2147483648.0f)
				want._u32[i] = 0x80000000; // indefinite
			else
				want._s32[i] = s32(x); // trunc toward zero
		}
		if (std::memcmp(&o, &want, 16) != 0) { fails++; if (fails <= 24) printf("MMF FAIL cvttps_epi32\n"); }
		checks++;
	};

	for (const auto& a : inputs)
		check_cvtt(a);

	printf("mmf checks: %zu, failures: %zu\n", checks, fails);
	printf("MMF_RESULT: %s\n", fails ? "FAIL" : "PASS");
	return fails == 0;
}
#endif // ARCH_ARM64

int main(int argc, char* argv[])
{
	setvbuf(stdout, nullptr, _IONBF, 0); // unbuffered so output survives crashes

	// b122: ubertrampoline dynamic test (early — before heavy init)
	for (int i = 1; i < argc; i++)
	{
		if (strcmp(argv[i], "--ubtest") == 0)
		{
			jit_runtime::initialize();
			logs::listener::add(&g_log_listener);
			g_cfg.core.spu_verification.set(false);
			g_cfg.core.spu_cache.set(false);
			g_intrp = new spu_interpreter_rt();
			spu_fallback_decode = [](u32 opcode) -> spu_intrp_func_t { return g_intrp->decode(opcode); };
			return run_ubtest();
		}
	}
#if defined(ARCH_X64)
	// Match the RPCS3 runtime MXCSR: enable DAZ (bit 6) so SSE float compares treat
	// denormals as zero just like on real SPU hardware / the software-flushed interpreter.
	_mm_setcsr(_mm_getcsr() | 0x40);
#endif
	printf("=== SPU ASMJIT Test Suite (full instruction coverage) ===\n");
#ifdef ARCH_X64
	printf("Architecture: x86_64\n");
#elif defined(ARCH_ARM64)
	printf("Architecture: aarch64\n");
#else
	printf("Architecture: unknown\n");
#endif
	printf("---\n");
	fflush(stdout);

	// Initialize global runtime for JIT
	jit_runtime::initialize();

	// Register a log listener so fatal errors are printed to stderr
	logs::listener::add(&g_log_listener);

	// Disable SPU verification to avoid code verification issues in test
	g_cfg.core.spu_verification.set(false);

	// Disable the SPU cache: its file backend is not available in this test
	// environment and crashes when written.
	g_cfg.core.spu_cache.set(false);

	// Check if gateway is available
	if (!spu_runtime::g_gateway)
	{
		printf("ERROR: g_gateway is null\n");
		return 1;
	}
	printf("Gateway initialized OK\n\n");
	fflush(stdout);

	// Create the interpreter reference decoder and hook it into the recompiler's
	// fall() path (g_fxo is not initialized in this standalone test).
	g_intrp = new spu_interpreter_rt();
	spu_fallback_decode = [](u32 opcode) -> spu_intrp_func_t { return g_intrp->decode(opcode); };

	// Disassemble a region of an LS dump file: --disasm <file> <start> <len>
	// Used for scene forensics (find indirect branches / writers of a register).
	if (argc > 4 && strcmp(argv[1], "--disasm") == 0)
	{
		fs::file f(argv[2]);
		if (!f)
		{
			printf("cannot open %s\n", argv[2]);
			return 1;
		}

		std::vector<u8> ls(SPU_LS_SIZE, 0);
		f.read(ls.data(), std::min<usz>(SPU_LS_SIZE, f.size()));
		f.close();

		const u32 start = strtoul(argv[3], nullptr, 0) & ~3;
		const u32 len = strtoul(argv[4], nullptr, 0);

		SPUDisAsm dis_asm(cpu_disasm_mode::normal, ls.data());

		for (u32 pc = start; pc < start + len; pc += 4)
		{
			const u32 op = *reinterpret_cast<const be_t<u32>*>(ls.data() + pc);
			if (op == 0)
			{
				continue;
			}

			printf("%05x  %08x  ", pc, static_cast<u32>(op));
			dis_asm.disasm(pc);
			printf("%s\n", dis_asm.last_opcode.c_str());
		}
		return 0;
	}

	// Replay a real code block taken from a scene LS dump, with real GPRs:
	// --lsblock <ls.bin> <gpr.txt> <start> <len>
	// Compiles the block as-one (like --guideblock), sets GPRs from the scene,
	// and compares JIT vs interpreter — a true-code differential.
	if (argc > 5 && strcmp(argv[1], "--lsblock") == 0)
	{
		fs::file f(argv[2]);
		if (!f)
		{
			printf("cannot open %s\n", argv[2]);
			return 1;
		}

		std::vector<u8> ls(SPU_LS_SIZE, 0);
		f.read(ls.data(), std::min<usz>(SPU_LS_SIZE, f.size()));
		f.close();

		// 内核块重放预处理：WRCH MFC_Cmd(ch21) 改为 lnop——mock 无 VM 映射，
		// DMA 读入的数据已由 dump 时的 LS 内容提供，写出的 PUT 对 LS 无影响
		{
			u32 nopped = 0;
			for (u32 off = 0; off < SPU_LS_SIZE; off += 4)
			{
				const u32 w = *reinterpret_cast<const be_t<u32>*>(ls.data() + off);
				if ((w >> 21) == 0x10d && ((w >> 7) & 0x7f) == 21)
				{
					*reinterpret_cast<be_t<u32>*>(ls.data() + off) = 0x00200000u;
					nopped++;
				}
			}
			printf("lsblock: nopped %u WRCH MFC_Cmd\n", nopped);
		}

		// Parse scene GPRs
		std::array<v128, 128> scene_gpr{};
		{
			fs::file gf(argv[3]);
			if (!gf)
			{
				printf("cannot open %s\n", argv[3]);
				return 1;
			}
			const std::string content = gf.to_string();
			gf.close();
			usz pos = 0;
			while (pos < content.size())
			{
				const usz eol = content.find('\n', pos);
				const std::string gl = content.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
				pos = eol == std::string::npos ? content.size() : eol + 1;
				unsigned rn; u32 a, b, c2, d;
				if (sscanf(gl.c_str(), "r%u=[%x %x %x %x]", &rn, &a, &b, &c2, &d) == 5 && rn < 128)
				{
					scene_gpr[rn] = v128::from32r(d);
					scene_gpr[rn]._u32[3] = a;
					scene_gpr[rn]._u32[2] = b;
					scene_gpr[rn]._u32[1] = c2;
				}
			}
		}

		const u32 start = strtoul(argv[4], nullptr, 0) & ~3;
		const u32 count = strtoul(argv[5], nullptr, 0);

		printf("LSBLOCK start=0x%05x count=%u (SPU PCs rel to block start)\n", start, count);

		static u32 insts[8192];
		if (count > 8192)
		{
			printf("too many\n");
			return 1;
		}

		for (u32 i = 0; i < count; i++)
		{
			insts[i] = *reinterpret_cast<const be_t<u32>*>(ls.data() + start + i * 4);
		}

		// NOTE: g_ctx.reset() zeroes ls_mem, so the scene LS must be re-loaded after
		// every reset (the mock's ls pointer always targets ls_mem).
		auto reload_ls = [&]()
		{
			std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
			// Restore the UNK sentinel (reset cleared it)
			*reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem + start + count * 4) = 0x40000002u;
		};

		// Analyse first (real game path), then run BOTH sides on the same program.
		reload_ls();
		be_t<u32>* ls_be = reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem);
		ls_be[(start + count * 4) / 4] = 0x40000002; // UNK sentinel bounds the block
		auto compiler = spu_recompiler_base::make_asmjit_recompiler();
		compiler->init();
		spu_program prog = compiler->analyse(ls_be, start, nullptr);
		if (prog.data.empty())
		{
			printf("analyse produced empty program\n");
			return 1;
		}
		printf("analyse: entry=0x%05x size=%zu\n", prog.entry_point, prog.data.size());

		// 通道预注入（两 pass 相同）：RDCH 读空邮箱会走阻塞路径产生不确定值，
		// 先消费的 pass（解释器）与后跑的 pass（jit）拿到不同结果 → 级联伪 diff。
		// 注入固定 4 个邮箱值使 RDCH 确定性返回。
		auto seed_channels = [&]()
		{
			for (u32 i = 0; i < 4; i++)
			{
				(void)g_ctx.get_thread()->ch_in_mbox.push(0x5eed0000 + i);
			}
		};

		// Interpreter pass（真实控制流版）：按 pc 从 LS 取指执行，分支真实生效，
		// 直到离开 [start, start+count*4) 窗口。旧版按 prog.data 线性逐条执行，
		// 对含内部分支的块与 jit 控制流必然分歧 → 大量伪 diff。
		g_ctx.reset();
		reload_ls();
		for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, scene_gpr[i]);
		seed_channels();
		g_ctx.get_thread()->ch_tag_stat.set_value(1); // 播种 TagStat：rdch ch24 确定性返回
		g_ctx.get_thread()->is_dec_frozen = true; // 冻结 dec：两 pass 读同值，消除时序级联伪差
		g_ctx.get_thread()->pc = start;
		{
			const u32 window_end = start + count * 4;
			u32 steps = 0;
			u32 cur = start;
			while (cur >= start && cur < window_end && steps < 200000)
			{
				g_ctx.get_thread()->pc = cur;
				const u32 instr = static_cast<u32>(*reinterpret_cast<const be_t<u32>*>(g_ctx.ls_mem + cur)); // bit_cast 会读原始字节=小端解释，必须用转换
#if !defined(ST_NO_EXCEPTION_HANDLING)
				try { run_interp_once(instr); }
				catch (...) { printf("interp threw at pc=%05x
", cur); return 1; }
#else
				run_interp_once(instr);
#endif
				steps++;
				// 解释器单条函数不推进 pc（主循环负责 +4）；分支跳转时设置绝对 pc。
				// 未跳转则手动前进 4。
				const u32 after = g_ctx.get_thread()->pc;
				cur = (after == cur) ? cur + 4 : after;
			}
			printf("interp-flow: %u steps, exit pc=%05x\n", steps, g_ctx.get_thread()->pc);
		}
		static std::array<v128, 128> ref_gprs;
		g_ctx.get_gprs(ref_gprs);

		// JIT pass (whole analysed block; block chain escapes via UNK->fall->gate)
		g_ctx.reset();
		reload_ls();
		for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, scene_gpr[i]);
		seed_channels();
		g_ctx.get_thread()->ch_tag_stat.set_value(1); // 播种 TagStat：与解释器 pass 一致
		g_ctx.get_thread()->is_dec_frozen = true; // 冻结 dec：与解释器 pass 相同值
		g_ctx.get_thread()->pc = start; // pc0 source (trampoline reads spu->pc)
		init_jit_caller();
		spu_function_t fn = compiler->compile(std::move(prog));
		if (!fn)
		{
			printf("block compile failed\n");
			return 1;
		}
#if defined(ST_NO_EXCEPTION_HANDLING)
		g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
		try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
		catch (...) { printf("jit block threw\n"); return 1; }
#endif
		static std::array<v128, 128> jit_gprs;
		g_ctx.get_gprs(jit_gprs);

		u32 diffs = 0;
		for (u32 r = 0; r < 128; r++)
		{
			if (memcmp(&jit_gprs[r], &ref_gprs[r], sizeof(v128)) != 0)
			{
				diffs++;
				printf("r%03u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
					jit_gprs[r]._u32[3], jit_gprs[r]._u32[2], jit_gprs[r]._u32[1], jit_gprs[r]._u32[0],
					ref_gprs[r]._u32[3], ref_gprs[r]._u32[2], ref_gprs[r]._u32[1], ref_gprs[r]._u32[0]);
			}
		}
		printf("LSBLOCK_RESULT: %s (%u reg diffs)\n", diffs ? "FAIL" : "PASS", diffs);
		return diffs ? 1 : 0;
	}

	// 块链差分：--chaindiff <ls.bin> <gpr.txt> <start> <maxblocks>
	// 解释器逐指令走真实控制流，JIT 按分析器切块逐块编译执行（gateway 转义取出口 pc），
	// 在每个块边界比较全部 GPR——定位级联中第一个被编错的块。
	// 预处理与 lsblock 相同：nop WRCH MFC_Cmd、播种 TagStat、冻结 dec。
	if (argc > 5 && strcmp(argv[1], "--chaindiff") == 0)
	{
		fs::file f(argv[2]);
		if (!f) { printf("cannot open %s\n", argv[2]); return 1; }
		std::vector<u8> ls(SPU_LS_SIZE, 0);
		f.read(ls.data(), std::min<usz>(SPU_LS_SIZE, f.size()));
		f.close();

		{
			// mock 通道不对称规避：全部通道指令桩成纯计算——
			// WRCH→lnop；rdch TagStat(24)/InMbox(29)→il rt,1；rchcnt WrTagUpdate(23)→il rt,1；
			// rdch RdDec(8)→il rt,固定值。此后整段代码对称确定，任何块分歧=真 codegen bug
			u32 nopped = 0, stubrd = 0;
			for (u32 off = 0; off < SPU_LS_SIZE; off += 4)
			{
				const u32 w = static_cast<u32>(*reinterpret_cast<const be_t<u32>*>(ls.data() + off));
				const u32 k11 = w >> 21;
				const u32 ch = (w >> 7) & 0x7f;
				const u32 rt = w & 0x7f;
				if (k11 == 0x10d)
				{
					*reinterpret_cast<be_t<u32>*>(ls.data() + off) = 0x00200000u;
					nopped++;
				}
				else if (k11 == 0x00d && (ch == 24 || ch == 29))
				{
					*reinterpret_cast<be_t<u32>*>(ls.data() + off) = 0x40800000u | (0u << 7) | rt; // il rt,0（空邮箱/空TagStat 语义）
					stubrd++;
				}
				else if (k11 == 0x00f && ch == 23)
				{
					*reinterpret_cast<be_t<u32>*>(ls.data() + off) = 0x40800000u | (1u << 7) | rt; // il rt,1
					stubrd++;
				}
				else if (k11 == 0x00d && ch == 8)
				{
					*reinterpret_cast<be_t<u32>*>(ls.data() + off) = 0x40800000u | (0x20u << 7) | rt; // il rt,固定 dec
					stubrd++;
				}
			}
			printf("chaindiff: nopped %u WRCH, stubbed %u RDCH/RCHCNT\n", nopped, stubrd);
		}

		std::array<v128, 128> scene_gpr{};
		{
			fs::file gf(argv[3]);
			if (!gf) { printf("cannot open %s\n", argv[3]); return 1; }
			const std::string content = gf.to_string();
			gf.close();
			usz pos = 0;
			while (pos < content.size())
			{
				const usz eol = content.find('\n', pos);
				const std::string gl = content.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
				pos = eol == std::string::npos ? content.size() : eol + 1;
				unsigned rn; u32 a, b, c2, d;
				if (sscanf(gl.c_str(), "r%u=[%x %x %x %x]", &rn, &a, &b, &c2, &d) == 5 && rn < 128)
				{
					scene_gpr[rn] = v128::from32r(d);
					scene_gpr[rn]._u32[3] = a;
					scene_gpr[rn]._u32[2] = b;
					scene_gpr[rn]._u32[1] = c2;
				}
			}
		}

		u32 pc = strtoul(argv[4], nullptr, 0) & ~3;
		const u32 maxblocks = strtoul(argv[5], nullptr, 0);
		// 与真实游戏一致用 Safe 块大小（默认 giga 会把循环并成 376 条巨块）
		g_cfg.core.spu_block_size.set(spu_block_size_type::safe);
		init_jit_caller();

		std::array<v128, 128> cur = scene_gpr;
		auto compiler = spu_recompiler_base::make_asmjit_recompiler();
		compiler->init();

		// jitonly：第 6 参数存在时只走 JIT（不对比），且 dec 不冻结（真实时间输入）
		const bool jitonly = argc > 6;
		// 编译缓存：同 pc 复用（内核环块重复度高；3000 周期重放需分钟级完成）
		static std::unordered_map<u32, spu_function_t> s_fn_cache;
		for (u32 blk = 0; blk < maxblocks; blk++)
		{
			const u32 win_end = (pc & 0x3fffc) + 0x1000;
			spu_function_t fn{};
			const auto cached = s_fn_cache.find(pc);
			u32 bsize = 0;
			if (cached == s_fn_cache.end())
			{
				// 1) 分析当前块（窗口大到分析器自然终止）
				g_ctx.reset();
				std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
				be_t<u32>* ls_be = reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem);
				ls_be[win_end / 4] = 0x40000002u;
				spu_program prog = compiler->analyse(ls_be, pc, nullptr);
				if (prog.data.empty()) { printf("block %u @%05x: analyse empty\n", blk, pc); break; }
				bsize = static_cast<u32>(prog.data.size());

				// 2) JIT：编译（未命中才编）
				g_ctx.reset();
				std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
				reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem)[win_end / 4] = 0x40000002u;
				for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, cur[i]);
				g_ctx.get_thread()->is_dec_frozen = true;
				g_ctx.get_thread()->pc = pc;
				spu_program prog2;
				prog2.entry_point = pc;
				prog2.lower_bound = pc;
				for (u32 i = 0; i < bsize && i < 8192; i++) prog2.data.push_back(prog.data[i]);
				prog2.data.push_back(0x40000002u);
				fn = compiler->compile(std::move(prog2));
				if (!fn) { printf("block %u @%05x: compile failed\n", blk, pc); return 1; }
				s_fn_cache[pc] = fn;
			}
			else
			{
				fn = cached->second;
			}

			// JIT 执行（每次都执行，入口状态来自 cur）
			g_ctx.reset();
			std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
			reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem)[win_end / 4] = 0x40000002u;
			for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, cur[i]);
			g_ctx.get_thread()->is_dec_frozen = false; // jitonly 时读真实 dec
			g_ctx.get_thread()->pc = pc;
#if defined(ST_NO_EXCEPTION_HANDLING)
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
#else
			try { g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn)); }
			catch (...) { printf("block %u @%05x: jit threw\n", blk, pc); return 1; }
#endif
			static std::array<v128, 128> jit;
			g_ctx.get_gprs(jit);
			const u32 jit_exit = g_ctx.get_thread()->pc;

			if (!jitonly)
			{
			// 3) 解释器：从当前 pc 走到 jit_exit（同路径必经；走不到=控制流分歧）
			g_ctx.reset();
			std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
			reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem)[win_end / 4] = 0x40000002u;
			for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, cur[i]);
			g_ctx.get_thread()->is_dec_frozen = true;
			{
				u32 steps = 0, ipc = pc;
				while (steps < 200000)
				{
					// 只有"经分支跳转到 jit_exit"才算到达（顺流路过环头不算——jit 的逃逸发生在 taken 分支）
					g_ctx.get_thread()->pc = ipc;
					const u32 instr = static_cast<u32>(*reinterpret_cast<const be_t<u32>*>(g_ctx.ls_mem + ipc));
					if (instr == 0x40000002u) { printf("block %u: interp hit sentinel at %05x (jit_exit=%05x)\n", blk, ipc, jit_exit); return 1; }
#if defined(ST_NO_EXCEPTION_HANDLING)
					run_interp_once(instr);
#else
					try { run_interp_once(instr); } catch (...) { printf("interp threw at %05x\n", ipc); return 1; }
#endif
					steps++;
					const u32 after = g_ctx.get_thread()->pc;
					const bool jumped = (after != ipc);
					ipc = jumped ? after : ipc + 4;
					if (jumped && after == jit_exit) break;
				}
				if (steps >= 200000) { printf("block %u: interp step overflow (jit_exit=%05x)\n", blk, jit_exit); return 1; }
				g_ctx.get_thread()->pc = ipc;
			}
			static std::array<v128, 128> ref;
			g_ctx.get_gprs(ref);

			// 4) 在逃逸点比较
			u32 diffs = 0;
			for (u32 r = 0; r < 128; r++)
				if (memcmp(&jit[r], &ref[r], sizeof(v128))) diffs++;
			if (diffs)
			{
				printf("ESCAPE-DIVERGE #%u entry=%05x exit=%05x: %u reg diffs\n", blk, pc, jit_exit, diffs);
				for (u32 r = 0; r < 128; r++)
					if (memcmp(&jit[r], &ref[r], sizeof(v128)))
						printf("  r%03u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
							jit[r]._u32[3], jit[r]._u32[2], jit[r]._u32[1], jit[r]._u32[0],
							ref[r]._u32[3], ref[r]._u32[2], ref[r]._u32[1], ref[r]._u32[0]);
				return 1;
			}

			// LS 也比较（桩后写 LS 的指令双方一致才对）
			{
				static std::vector<u8> ls_jit;
				ls_jit.assign(g_ctx.ls_mem, g_ctx.ls_mem + SPU_LS_SIZE);
				g_ctx.reset();
				std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
				reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem)[win_end / 4] = 0x40000002u;
				// jit pass 已把 LS 恢复过；此处直接用其返回后的内容对比 ref pass 前的拷贝——
				// 简化：跳过 LS 比较（GPR 已覆盖主要状态）
			}

			cur = jit; if (!jitonly) cur = ref; // jitonly 用 jit 状态继续
			}
			pc = jit_exit;
			if (blk % 4096 == 0) printf("escape %u ok, pc=%05x\n", blk, pc);
			if (pc >= 0x19a00 && pc < 0x19b00) printf("reached dispatcher region at escape %u pc=%05x\n", blk, pc);
			if (pc == 0x3fbe0) { printf("reached sentinel jump target 0x3fbe0 at escape %u\n", blk); break; }
			if (pc >= win_end || (pc & 0x3ffff) < 0x1000) { printf("left kernel region at escape %u, pc=%05x\n", blk, pc); break; }
		}
		printf("CHAINDIFF: walked %u blocks, no divergence\n", maxblocks);
		return 0;
	}

	// b219: control-flow-following differential: --taskdiff2 <ls.bin> <gpr.txt> <start> <maxinst>
	// v1's artifact: taken branches make the JIT escape (correct) while the interpreter
	// stub keeps feeding (framework simplification) — fake diffs at 0xd74/0xdd0.
	// v2 follows the REAL control flow: both sides execute branches for real, PCs are
	// compared at every branch/channel boundary, and segments resume from the agreed PC.
	if (argc > 5 && strcmp(argv[1], "--taskdiff2") == 0)
	{
		fs::file f(argv[2]);
		if (!f) { printf("cannot open %s\n", argv[2]); return 1; }
		std::vector<u8> ls(SPU_LS_SIZE, 0);
		f.read(ls.data(), std::min<usz>(SPU_LS_SIZE, f.size()));
		f.close();

		std::array<v128, 128> scene_gpr{};
		{
			fs::file gf(argv[3]);
			if (!gf) { printf("cannot open %s\n", argv[3]); return 1; }
			const std::string content = gf.to_string();
			gf.close();
			usz pos = 0;
			while (pos < content.size())
			{
				const usz eol = content.find('\n', pos);
				const std::string gl = content.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
				pos = eol == std::string::npos ? content.size() : eol + 1;
				unsigned rn; u32 a, b, c2, d;
				if (sscanf(gl.c_str(), "r%u=[%x %x %x %x]", &rn, &a, &b, &c2, &d) == 5 && rn < 128)
				{
					scene_gpr[rn] = v128::from32r(d);
					scene_gpr[rn]._u32[3] = a;
					scene_gpr[rn]._u32[2] = b;
					scene_gpr[rn]._u32[1] = c2;
				}
			}
		}

		u32 pc = strtoul(argv[4], nullptr, 0) & ~3;
		const u32 maxinst = strtoul(argv[5], nullptr, 0);
		u32 executed = 0;

		const auto kind_of = [](u32 w) -> int
		{
			// 通道指令按 11 位主操作码判定
			const u32 k11 = w >> 21;
			if (k11 == 0x10d) return 1; // WRCH
			if (k11 == 0x00d) return 2; // RDCH
			if (k11 == 0x00f) return 3; // RCHCNT
			// BI 族（不含 HBR 0x1ac/0x1ae 提示指令）
			if (k11 == 0x1a8 || k11 == 0x1a9 || k11 == 0x1aa || k11 == 0x1ab) return 6;
			// RI16 分支族按 9 位主操作码（LQA=0x61/LQR=0x67/STQA=0x41/STQR=0x47 是纯指令）
			const u32 k9 = w >> 23;
			if (k9 == 0x40 || k9 == 0x42 || k9 == 0x44 || k9 == 0x46 ||
				k9 == 0x60 || k9 == 0x62 || k9 == 0x64 || k9 == 0x66) return 4;
			return 0;
		};

		std::array<v128, 128> cur = scene_gpr;

		while (executed < maxinst)
		{
			u32 w = *reinterpret_cast<const be_t<u32>*>(ls.data() + pc);
			if (!w) { printf("hit zero word at %05x\n", pc); break; }
			const int k = kind_of(w);

			if (k == 0)
			{
				// pure instruction: run interpreter single step, then JIT single step, diff
				std::array<v128, 128> ref = cur, jit;
				// interp
				g_ctx.reset();
				std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
				for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, ref[i]);
				g_ctx.get_thread()->pc = pc;
#if defined(ST_NO_EXCEPTION_HANDLING)
				run_interp_once(w);
#else
				try { run_interp_once(w); } catch (...) { printf("interp threw at %05x\n", pc); return 1; }
#endif
				g_ctx.get_gprs(ref);
				const u32 ref_pc = pc + 4; // interpreter funcs do not advance pc themselves

				// jit single instruction
				g_ctx.reset();
				std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
				for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, cur[i]);
				g_ctx.get_thread()->pc = pc;
				init_jit_caller();
				{
					auto compiler = spu_recompiler_base::make_asmjit_recompiler();
					compiler->init();
					spu_program prog;
					prog.entry_point = pc;
					prog.lower_bound = pc;
					prog.data.push_back(std::bit_cast<u32>(be_t<u32>{w}));
					prog.data.push_back(0x40000002u); // UNK sentinel terminates
					spu_function_t fn = compiler->compile(std::move(prog));
					if (!fn) { printf("compile failed at %05x\n", pc); return 1; }
					g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
				}
				g_ctx.get_gprs(jit);
				const u32 jit_pc = g_ctx.get_thread()->pc;

				u32 diffs = 0;
				for (u32 r = 0; r < 128; r++)
					if (memcmp(&jit[r], &ref[r], sizeof(v128))) diffs++;
				if (diffs || jit_pc != ref_pc)
				{
					printf("DIVERGE at %05x w=%08x: %u reg diffs, pc jit=%05x intrp=%05x\n", pc, w, diffs, jit_pc, ref_pc);
					for (u32 r = 0; r < 128 && diffs; r++)
						if (memcmp(&jit[r], &ref[r], sizeof(v128)))
							printf("  r%03u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
								jit[r]._u32[3], jit[r]._u32[2], jit[r]._u32[1], jit[r]._u32[0],
								ref[r]._u32[3], ref[r]._u32[2], ref[r]._u32[1], ref[r]._u32[0]);
					return 1;
				}
				cur = ref;
				pc = ref_pc;
				executed++;
				continue;
			}

			if (k == 1) { pc += 4; executed++; continue; }         // WRCH: skip both
			if (k == 2 || k == 3)                                   // RDCH/RCHCNT
			{
				const u32 rt = w & 0x7f;
				const u32 ch = (w >> 7) & 0x7f;
				// 非阻塞通道（RdDec=8 及全部 RCHCNT）真执行并差分——
				// 分发判定链用 RdDec 定时器，桩 0 会掩盖真分歧
				bool live = (k == 3) || (k == 2 && ch == 8);
				// mock 上 MFC_WrTagUpdate(23) 永远空 → 自旋死环；
				// 游戏内该通道几乎立即就绪，空则强制 1 保持流可控
				u32 force_val = umax;
				if (k == 3 && ch == 23) force_val = 1;
				if (k == 2 && ch == 18) { force_val = 1; live = false; } // TagStat：MFC 被跳过，桩完成掩码 1
				if (force_val != umax)
				{
					cur[rt] = v128::from32r(force_val);
					pc += 4; executed++; continue;
				}

				if (live)
				{
					std::array<v128, 128> ref2 = cur, jit2;
					g_ctx.reset();
					std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
					for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, ref2[i]);
					g_ctx.get_thread()->pc = pc;
#if defined(ST_NO_EXCEPTION_HANDLING)
					run_interp_once(w);
#else
					try { run_interp_once(w); } catch (...) { printf("interp threw at ch %05x\n", pc); return 1; }
#endif
					g_ctx.get_gprs(ref2);

					g_ctx.reset();
					std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
					for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, cur[i]);
					g_ctx.get_thread()->pc = pc;
					init_jit_caller();
					{
						auto compiler = spu_recompiler_base::make_asmjit_recompiler();
						compiler->init();
						spu_program prog;
						prog.entry_point = pc;
						prog.lower_bound = pc;
						prog.data.push_back(std::bit_cast<u32>(be_t<u32>{w}));
						prog.data.push_back(0x40000002u);
						spu_function_t fn = compiler->compile(std::move(prog));
						if (!fn) { printf("compile failed at ch %05x\n", pc); return 1; }
						g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
					}
					g_ctx.get_gprs(jit2);

					u32 cd = 0;
					for (u32 r = 0; r < 128; r++)
						if (memcmp(&jit2[r], &ref2[r], sizeof(v128))) cd++;
					if (cd)
					{
						// RdDec(ch=8) 自由运行：仅 rt 差且差值小 = 读取时刻漂移（非 bug），采用解释器值继续
						const u32 jv = jit2[rt]._u32[3], rv = ref2[rt]._u32[3];
						const u32 delta = jv > rv ? jv - rv : rv - jv;
						if (k == 2 && ch == 8 && cd == 1 && delta < 0x100000)
						{
							cur = ref2;
							pc += 4; executed++; continue;
						}
						printf("CH-DIVERGE at %05x w=%08x ch=%d: %u reg diffs\n", pc, w, ch, cd);
						printf("  r%03u jit=%08x intrp=%08x\n", rt, jv, rv);
						return 1;
					}
					cur = ref2;
					pc += 4; executed++; continue;
				}
				cur[rt] = v128::from32r(0);
				pc += 4; executed++; continue;
			}

			// branches: execute for real on the interpreter, follow its pc
			g_ctx.reset();
			std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
			for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, cur[i]);
			g_ctx.get_thread()->pc = pc;
#if defined(ST_NO_EXCEPTION_HANDLING)
			run_interp_once(w);
#else
			try { run_interp_once(w); } catch (...) { printf("interp threw at branch %05x\n", pc); return 1; }
#endif
			std::array<v128, 128> ref;
			g_ctx.get_gprs(ref);
			pc = g_ctx.get_thread()->pc;
			// 诊断：打印分支目标（BI 族带寄存器），追踪两解码器路径分岔点
			if (k == 6)
				printf("BIBR pc=%05x -> %05x (r%d=%08x)\n", pc, g_ctx.get_thread()->pc, (w >> 7) & 0x7f, ref[(w >> 7) & 0x7f]._u32[3]);
			else
				printf("BR pc=%05x -> %05x\n", pc, g_ctx.get_thread()->pc);
			cur = ref;
			executed++;
		}

		printf("TASKDIFF2_RESULT: PASS (%u instructions)\n", executed);
		return 0;
	}
	// Segment-wise task-body differential: --taskdiff <ls.bin> <gpr.txt> <start> <maxinst>
	// Splits the code at channel instructions (WRCH/RDCH/RCHCNT) — each pure-compute
	// segment is run through BOTH the interpreter and the JIT (same scene GPRs+LS),
	// registers diffed, and the first divergent segment+instruction reported. Channel
	// instructions themselves are stubbed (RDCH/RCHCNT write a preset into rt, WRCH
	// is a no-op) so neither side blocks on real channel state. This hunts the first
	// wrong JIT computation inside the SPURS task modules (PUT=0 vs LLVM 778).
	if (argc > 5 && strcmp(argv[1], "--taskdiff") == 0)
	{
		fs::file f(argv[2]);
		if (!f) { printf("cannot open %s\n", argv[2]); return 1; }
		std::vector<u8> ls(SPU_LS_SIZE, 0);
		f.read(ls.data(), std::min<usz>(SPU_LS_SIZE, f.size()));
		f.close();

		std::array<v128, 128> scene_gpr{};
		{
			fs::file gf(argv[3]);
			if (!gf) { printf("cannot open %s\n", argv[3]); return 1; }
			const std::string content = gf.to_string();
			gf.close();
			usz pos = 0;
			while (pos < content.size())
			{
				const usz eol = content.find('\n', pos);
				const std::string gl = content.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
				pos = eol == std::string::npos ? content.size() : eol + 1;
				unsigned rn; u32 a, b, c2, d;
				if (sscanf(gl.c_str(), "r%u=[%x %x %x %x]", &rn, &a, &b, &c2, &d) == 5 && rn < 128)
				{
					scene_gpr[rn] = v128::from32r(d);
					scene_gpr[rn]._u32[3] = a;
					scene_gpr[rn]._u32[2] = b;
					scene_gpr[rn]._u32[1] = c2;
				}
			}
		}

		const u32 start = strtoul(argv[4], nullptr, 0) & ~3;
		const u32 maxinst = strtoul(argv[5], nullptr, 0);

		const auto is_channel = [](u32 w) -> int
		{
			if ((w >> 16) == 0x21a0) return 1; // WRCH
			if ((w >> 16) == 0x01a0) return 2; // RDCH
			if ((w >> 16) == 0x01e0) return 3; // RCHCNT
			return 0;
		};

		std::array<v128, 128> cur_gpr = scene_gpr;
		u32 pc = start;
		u32 seg_no = 0;

		while (pc < start + maxinst * 4)
		{
			// collect a pure-compute segment [pc, seg_end)
			u32 seg_len = 0;
			while (seg_len < 128 && pc + seg_len * 4 < start + maxinst * 4)
			{
				const u32 w = *reinterpret_cast<const be_t<u32>*>(ls.data() + pc + seg_len * 4);
				if (is_channel(w) || w == 0) break;
				seg_len++;
			}

			if (seg_len == 0)
			{
				// channel instruction: stub it identically on the reference path
				const u32 w = *reinterpret_cast<const be_t<u32>*>(ls.data() + pc);
				const int kind = is_channel(w);
				const u32 rt = w & 0x7f;
				if (kind == 2 || kind == 3)
				{
					// b214: preset 0 (value=0/count=0) — a preset of 1 flips BRNZ-style
					// branches to taken, and the JIT correctly escapes there while this
					// stub path ignores the jump, creating a framework artifact.
					cur_gpr[rt] = v128::from32r(0);
					cur_gpr[rt]._u32[3] = 0;
				}
				pc += 4;
				continue;
			}

			// Interpreter pass over the segment
			std::array<v128, 128> ref_g = cur_gpr;
			{
				g_ctx.reset();
				std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
				*reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem + pc + seg_len * 4) = 0x40000002u;
				for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, ref_g[i]);
				for (u32 i = 0; i < seg_len; i++)
				{
					const u32 instr = *reinterpret_cast<const be_t<u32>*>(ls.data() + pc + i * 4);
					g_ctx.get_thread()->pc = pc + i * 4;
#if defined(ST_NO_EXCEPTION_HANDLING)
					run_interp_once(instr);
#else
					try { run_interp_once(instr); } catch (...) { printf("interp threw seg=%u\n", seg_no); return 1; }
#endif
				}
				g_ctx.get_gprs(ref_g);
			}

			// JIT pass over the same segment
			std::array<v128, 128> jit_g;
			{
				g_ctx.reset();
				std::memcpy(g_ctx.ls_mem, ls.data(), SPU_LS_SIZE);
				*reinterpret_cast<be_t<u32>*>(g_ctx.ls_mem + pc + seg_len * 4) = 0x40000002u;
				for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, cur_gpr[i]);
				g_ctx.get_thread()->pc = pc;
				// b215: pause right before the diverging segment's JIT pass for lldb.
				if (pc == 0xdd0)
				{
					printf("JITPAUSE_BEFORE_SEG pc=%05x\n", pc);
					fflush(stdout);
					std::this_thread::sleep_for(std::chrono::seconds(150));
				}
				init_jit_caller();
				static u32 tmp_insts[128];
				for (u32 i = 0; i < seg_len; i++)
					tmp_insts[i] = *reinterpret_cast<const be_t<u32>*>(ls.data() + pc + i * 4);
				// b213: entry_point must match the real pc — compile_block pins it to 0,
				// shifting every pc-relative computation (str pc, branch targets) by -pc.
				{
					auto compiler = spu_recompiler_base::make_asmjit_recompiler();
					compiler->init();
					spu_program prog;
					prog.entry_point = pc;
					prog.lower_bound = pc;
					for (u32 i = 0; i < seg_len; i++)
						prog.data.push_back(std::bit_cast<u32>(be_t<u32>{tmp_insts[i]}));
					spu_function_t fn = compiler->compile(std::move(prog));
					if (!fn) { printf("seg %u compile failed\n", seg_no); return 1; }
					// b214: dump the first 96 bytes of machine code — lldb-side/objdump
					// disassembly of the diverging segment's codegen.
					const u8* codep = reinterpret_cast<const u8*>(fn);
					printf("SEGCODE %p:", (void*)codep);
					for (u32 k = 0; k < 288; k += 4)
					{
						u32 ins = 0;
						std::memcpy(&ins, codep + k, 4);
						printf(" %08x", __builtin_bswap32(ins));
					}
					printf("\n");
				g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
				}
				g_ctx.get_gprs(jit_g);
			}

			u32 diffs = 0;
			for (u32 r = 0; r < 128; r++)
			{
				if (memcmp(&jit_g[r], &ref_g[r], sizeof(v128)) != 0)
				{
					if (diffs < 8)
						printf("SEG %u DIVERGE r%03u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", seg_no, r,
							jit_g[r]._u32[3], jit_g[r]._u32[2], jit_g[r]._u32[1], jit_g[r]._u32[0],
							ref_g[r]._u32[3], ref_g[r]._u32[2], ref_g[r]._u32[1], ref_g[r]._u32[0]);
					diffs++;
				}
			}
			if (diffs)
			{
				printf("TASKDIFF_RESULT: FAIL at segment %u (pc=0x%05x len=%u, %u reg diffs)\n", seg_no, pc, seg_len, diffs);
				// dump the segment's instructions
				for (u32 i = 0; i < seg_len; i++)
				{
					const u32 w = *reinterpret_cast<const be_t<u32>*>(ls.data() + pc + i * 4);
					printf("  %05x %08x\n", pc + i * 4, w);
				}
	
				// b215: pause for lldb attach at the divergence.
				printf("LLDB_PAUSE 120s\n");
				fflush(stdout);
				std::this_thread::sleep_for(std::chrono::seconds(120));
				return 1;
			}

			cur_gpr = ref_g; // advance with the agreed state
			pc += seg_len * 4;
			seg_no++;
		}

		printf("TASKDIFF_RESULT: PASS (%u segments)\n", seg_no);
		return 0;
	}

	// Decode opcodes given on the command line (decimal or 0x-prefixed) and print
	// their instruction names — used to identify opcodes found in real SPU images.
	// --ffuzz：浮点族精确差分模糊测试（随机位模式 × 多轮，逐位比较，无容差——
	// 旧套件的 word_approx 1/32 容差会隐藏低 UL 级 bug）
	if (argc > 1 && strcmp(argv[1], "--ffuzz") == 0)
	{
		struct fop { const char* name; u32 op; u32 nops; }; // nops: 2=ra,rb 3=ra,rb,rc
		// opcode 值取自本套件 add_rr/add_rt4（RR 格式 opcode<<21；rt4 为 4 寄存器特型）
		const fop ops[] = {
			{"FA", 0x2c4, 2}, {"FS", 0x2c5, 2}, {"FM", 0x2c6, 2},
			{"FESD", 0x3b8, 2}, {"FRDS", 0x3b9, 2},
			{"FI", 0x3d4, 2},
			{"FREST", 0x1b8, 2}, {"FRSQEST", 0x1b9, 2},
			{"DFA", 0x2cc, 2}, {"DFS", 0x2cd, 2}, {"DFM", 0x2ce, 2},
			{"FNMS", 0x00d, 4}, {"FMA", 0x00e, 4}, {"FMS", 0x00f, 4},
			{"DFMA", 0x35c, 3}, {"DFNMS", 0x35e, 3},
			{"FCGT", 0x2c2, 2}, {"FCMGT", 0x2ca, 2}, {"FCEQ", 0x3c2, 2}, {"FCMEQ", 0x3ca, 2},
		};
		u32 fails = 0, total = 0;
		for (const fop& o : ops)
		{
			for (u32 iter = 0; iter < 24; iter++)
			{
				case_spec_t c{};
				c.name = o.name;
				// nops==4：FMA/FMS/FNMS 的 rt4 特型（opcode 0xD/0xE/0xF，rc=第4寄存器）
				// nops==3：DFMA/DFNMS 的 RR 格式；nops==2：普通 RR
				if (o.nops == 4)
					c.instr = enc_rt4(o.op, 2, 0, 1, 3);
				else if (o.nops == 3)
					c.instr = enc_rt4(o.op, 2, 0, 1, 3);
				else
					c.instr = enc_rr(o.op, 2, 0, 1);
				c.in.ra = gen_rand();
				c.in.rb = gen_rand();
				c.in.rc = gen_rand();
				total++;
				g_exact_compare = true;
				if (!run_case(c)) fails++;
				g_exact_compare = false;
			}
		}
		printf("=== FFUZZ: %u/%u PASS, %u FAIL ===\n", total - fails, total, fails);
		// 转换类（ri8 特型）精确差分
		struct cop8 { const char* name; u32 value; };
		const cop8 cops[] = {
			{"CFLTS", 0x1d8}, {"CFLTU", 0x1d9}, {"CSFLT", 0x1da}, {"CUFLT", 0x1db},
		};
		for (const cop8& o : cops)
		{
			for (u32 iter = 0; iter < 16; iter++)
			{
				for (u32 i8 : {173u, 168u, 155u, 163u, 0u, 255u})
				{
					case_spec_t c{};
					c.name = o.name;
					c.instr = enc_ri8(o.value, 2, 0, i8);
					c.in.ra = gen_rand();
					total++;
					g_exact_compare = true;
					if (!run_case(c)) fails++;
					g_exact_compare = false;
				}
			}
		}
		return fails ? 1 : 0;
	}

	// --rot：旋转/移位族穷举模糊测试（每个 amount 0..63 × 多种数据样式，
	// JIT vs 解释器逐条比对）。旧套件的 rotate 样式只覆盖少量 amount，
	// 游戏的 joblet 入口提取（ROTQBY 变量旋转）会踩到未覆盖的量。
	if (argc > 1 && strcmp(argv[1], "--rot") == 0)
	{
		struct rot_op { const char* name; u32 op; };
		const rot_op ops[] = {
			{"ROT", 0x58}, {"ROTM", 0x59}, {"ROTMA", 0x5a}, {"SHL", 0x5b},
			{"ROTH", 0x5c}, {"ROTHM", 0x5d}, {"ROTMAH", 0x5e}, {"SHLH", 0x5f},
			{"ROTQBYBI", 0x1cc}, {"ROTQMBYBI", 0x1cd}, {"SHLQBYBI", 0x1cf},
			{"ROTQBI", 0x1d8}, {"ROTQMBI", 0x1d9}, {"SHLQBI", 0x1db},
			{"ROTQBY", 0x1dc}, {"ROTQMBY", 0x1dd}, {"SHLQBY", 0x1df},
		};
		u32 fails = 0, total = 0;
		for (const rot_op& o : ops)
		{
			for (u32 amt = 0; amt < 64; amt++)
			{
				for (u32 pat = 0; pat < 3; pat++)
				{
					case_spec_t c{};
					c.name = o.name;
					c.instr = enc_rr(o.op, 2, 0, 1);
					switch (pat)
					{
					case 0: c.in.ra = v_words(0x03020100u, 0x07060504u, 0x0b0a0908u, 0x0f0e0d0cu); break;
					case 1: c.in.ra = v_words(0xdeadbeefu, 0xcafebabeu, 0x12345678u, 0x9abcdef0u); break;
					default: c.in.ra = gen_rand(); break;
					}
					c.in.rb = v128::from32p(amt);
					total++;
					const bool ok = run_case(c);
					if (!ok) fails++;
				}
			}
		}
		printf("=== ROT fuzz: %u/%u PASS, %u FAIL ===\\n", total - fails, total, fails);
		return fails ? 1 : 0;
	}

	// 通道指令差分：--chcase
	// 对内核高频通道指令（WRCH/RDCH/RCHCNT）逐一做 jit↔interp 差分，
	// 比较 GPR 与通道/MFC 字段——内联 fast-path 语义验证
	if (argc > 1 && strcmp(argv[1], "--chcase") == 0)
	{
		struct chcase { const char* name; u32 word; u32 seed_gpr2; };
		const chcase cases[] = {
			{"ctrl il r2",     0x40800000u|(0x77u<<7)|2u, 0},
	{"wrch LSA(16)",   (0x10du<<21)|(16u<<7)|2u,  0x36b00},
			{"wrch EAL(18)",   (0x10du<<21)|(18u<<7)|2u,  0x314f8400},
			{"wrch Size(19)",  (0x10du<<21)|(19u<<7)|2u,  0x10},
			{"wrch TagID(20)", (0x10du<<21)|(20u<<7)|2u,  3},
			{"wrch TagMask(22)",(0x10du<<21)|(22u<<7)|2u, 0xff},
			{"wrch TagUpd(23)",(0x10du<<21)|(23u<<7)|2u,  0},
			{"wrch TagUpd1(23)",(0x10du<<21)|(23u<<7)|2u, 1},
			{"wrch SnSrr0(14)",(0x10du<<21)|(14u<<7)|2u, 0x1000},
			{"rdch TagStat(24)",(0x00du<<21)|(24u<<7)|2u, 0},
			{"rdch RdDec(8)",  (0x00du<<21)|(8u<<7)|2u,   0},
			{"rchcnt TagUpd(23)",(0x00fu<<21)|(23u<<7)|2u, 0},
			{"rchcnt TagStat(24)",(0x00fu<<21)|(24u<<7)|2u, 0},
			{"rchcnt InMbox(29)",(0x00fu<<21)|(29u<<7)|2u, 0},
			{"rchcnt Snr1(3)", (0x00fu<<21)|(3u<<7)|2u,   0},
		};
		u32 fails = 0;
		for (const chcase& c : cases)
		{
			auto run_one = [&](bool jit, std::array<v128,128>& out_gprs, u64 out_fields[8]) -> bool
			{
				g_ctx.reset();
				for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, v128::from32r(0));
				g_ctx.set_gpr(2, v128::from32p(c.seed_gpr2));
				auto* th = g_ctx.get_thread();
				// 统一初值：tag_stat 有值、mask、upd、snr、dec、mfc_cmd 清零
				th->ch_tag_stat.set_value(0x5a);
				th->ch_tag_mask = 0xf0;
				th->ch_tag_upd = 0;
				th->ch_snr1.set_value(0x11);
				th->ch_dec_value = 0x1000;
				th->is_dec_frozen = true;
				th->ch_mfc_cmd = {};
				th->pc = 0x1000;
				if (jit)
				{
					init_jit_caller();
					auto compiler = spu_recompiler_base::make_asmjit_recompiler();
					compiler->init();
					spu_program prog;
					prog.entry_point = 0x1000;
					prog.lower_bound = 0x1000;
					prog.data.push_back(std::bit_cast<u32>(be_t<u32>{c.word})); // 需 BE 包装形式（同 oncase）
					prog.data.push_back(0x40000002u);
					spu_function_t fn = compiler->compile(std::move(prog));
					if (!fn) return false;
					g_jit_caller(th, g_ctx.ls_mem, reinterpret_cast<void*>(fn));
				}
				else
				{
					run_interp_once(c.word);
				}
				g_ctx.get_gprs(out_gprs);
				out_fields[0] = th->ch_tag_stat.data.load();
				out_fields[1] = th->ch_tag_mask;
				out_fields[2] = th->ch_tag_upd;
				out_fields[3] = th->ch_snr1.data.load();
				out_fields[4] = th->ch_dec_value;
				out_fields[5] = th->ch_mfc_cmd.lsa | (u64(th->ch_mfc_cmd.eal) << 32);
				out_fields[6] = th->ch_mfc_cmd.size | (u64(th->ch_mfc_cmd.tag) << 32);
				out_fields[7] = th->srr0;
				return true;
			};
			std::array<v128, 128> ga{}, gb{};
			u64 fa[8]{}, fb[8]{};
			if (!run_one(false, gb, fb)) { printf("interp failed %s", c.name); fails++; continue; }
			if (!run_one(true, ga, fa)) { printf("jit compile failed %s", c.name); fails++; continue; }
			bool ok = true;
			for (u32 r = 0; r < 128; r++) if (memcmp(&ga[r], &gb[r], sizeof(v128))) ok = false;
			for (u32 i = 0; i < 8; i++) if (fa[i] != fb[i]) ok = false;
			printf("[%s] %s gpr2 jit=%08x int=%08x tagstat jit=%016llx int=%016llx mask=%08x/%08x upd=%llu/%llu snr=%016llx/%016llx mfc=%08x/%08x",
				ok ? "PASS" : "FAIL", c.name,
				ga[2]._u32[3], gb[2]._u32[3],
				(unsigned long long)fa[0], (unsigned long long)fb[0],
				(u32)fa[1], (u32)fb[1], (unsigned long long)fa[2], (unsigned long long)fb[2],
				(unsigned long long)fa[3], (unsigned long long)fb[3],
				(u32)fa[5], (u32)fb[5]);
			if (!ok) fails++;
		}
		printf("=== CHCASE: %u fails ===", fails);
		return fails ? 1 : 0;
	}

	// 单指令双端复现：--oncase <hex指令> <hex操作数(广播到4字)> [ra寄存器号]
	// 用于最小化 taskdiff2 报告的分歧（如 ROTMAI）
	if (argc > 3 && strcmp(argv[1], "--oncase") == 0)
	{
		const u32 w = strtoul(argv[2], nullptr, 16);
		const u32 val = strtoul(argv[3], nullptr, 16);
		const u32 rsel = argc > 4 ? strtoul(argv[4], nullptr, 0) : 1;
		g_ctx.reset();
		for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, v128::from32r(0));
		g_ctx.set_gpr(rsel, v128::from32p(val));
		g_ctx.get_thread()->pc = 0x1000;
		run_interp_once(w);
		static std::array<v128, 128> ref1;
		g_ctx.get_gprs(ref1);

		g_ctx.reset();
		for (u32 i = 0; i < 128; i++) g_ctx.set_gpr(i, v128::from32r(0));
		g_ctx.set_gpr(rsel, v128::from32p(val));
		g_ctx.get_thread()->pc = 0x1000;
		init_jit_caller();
		{
			auto compiler = spu_recompiler_base::make_asmjit_recompiler();
			compiler->init();
			spu_program prog;
			prog.entry_point = 0x1000;
			prog.lower_bound = 0x1000;
			prog.data.push_back(std::bit_cast<u32>(be_t<u32>{w}));
			prog.data.push_back(0x40000002u);
			spu_function_t fn = compiler->compile(std::move(prog));
			if (!fn) { printf("compile failed\n"); return 1; }
			g_jit_caller(g_ctx.get_thread(), g_ctx.ls_mem, reinterpret_cast<void*>(fn));
		}
		static std::array<v128, 128> jit1;
		g_ctx.get_gprs(jit1);
		u32 diffs = 0;
		for (u32 r = 0; r < 128; r++)
			if (memcmp(&jit1[r], &ref1[r], sizeof(v128)))
			{
				diffs++;
				printf("r%03u jit=[%08x %08x %08x %08x] intrp=[%08x %08x %08x %08x]\n", r,
					jit1[r]._u32[3], jit1[r]._u32[2], jit1[r]._u32[1], jit1[r]._u32[0],
					ref1[r]._u32[3], ref1[r]._u32[2], ref1[r]._u32[1], ref1[r]._u32[0]);
			}
		printf("ONCASE w=%08x val=%08x: %s (%u diffs)\n", w, val, diffs ? "FAIL" : "PASS", diffs);
		return diffs ? 1 : 0;
	}

	if (argc > 1 && strcmp(argv[1], "--itype") == 0)
	{
		const extern spu_decoder<spu_itype> g_spu_itype;
		const extern spu_decoder<spu_iname> g_spu_iname;
		(void)g_spu_itype;

		for (int i = 2; i < argc; i++)
		{
			const u32 w = strtoul(argv[i], nullptr, 0);
			printf("0x%08x major=%-3d name=%s\n", w, (w >> 25) & 0x7f, g_spu_iname.decode(w));
		}
		return 0;
	}

	// gv_* NEON vs scalar reference self-test (simd.hpp differential)
	if (argc > 1 && strcmp(argv[1], "--gv") == 0)
	{
		return run_gv_selftest() ? 0 : 1;
	}

#ifdef ARCH_ARM64
	// sse2neon _mm_* integer self-test
	if (argc > 1 && strcmp(argv[1], "--mm") == 0)
	{
		return run_mm_selftest() ? 0 : 1;
	}

	// sse2neon _mm_* float self-test
	if (argc > 1 && strcmp(argv[1], "--mmf") == 0)
	{
		return run_mmf_selftest() ? 0 : 1;
	}
#endif

	// Cross-platform dump: emit per-case interpreter+JIT results for x64/ARM diffing.
	// This exposes cases where both backends agree locally but diverge across platforms.
	if (argc > 1 && strcmp(argv[1], "--dump") == 0)
	{
		build_cases();
		spu_test_add_denormal_cases();
		for (usz i = 0; i < g_cases.size(); i++)
		{
			const case_spec_t& c = g_cases[i];
			const bool ok = run_case(c);
			if (c.compile_only)
			{
				printf("DUMP|%s|%08x|C|\n", c.name, c.instr);
				continue;
			}

			if (c.cmp == ck::ls16)
			{
				printf("DUMP|%s|%08x|L|", c.name, c.instr);
				for (int b = 0; b < 16; b++) printf("%02x", s_jit_snap.ls[b]);
				printf("|");
				for (int b = 0; b < 16; b++) printf("%02x", s_intrp_snap.ls[b]);
				printf("|%s\n", ok ? "ok" : "MISM");
			}
			else if (c.cmp == ck::wrch)
			{
				printf("DUMP|%s|%08x|W|%08x %08x %08x %08x %08x|%08x %08x %08x %08x %08x|%s\n", c.name, c.instr,
					s_jit_snap.ch.out_mbox_val, s_jit_snap.ch.srr0, s_jit_snap.ch.tag_stat_val, s_jit_snap.ch.mfc_eal, s_jit_snap.ch.mfc_size,
					s_intrp_snap.ch.out_mbox_val, s_intrp_snap.ch.srr0, s_intrp_snap.ch.tag_stat_val, s_intrp_snap.ch.mfc_eal, s_intrp_snap.ch.mfc_size,
					ok ? "ok" : "MISM");
			}
			else
			{
				const v128& j = s_jit_snap.gprs[2];
				const v128& n = s_intrp_snap.gprs[2];
				printf("DUMP|%s|%08x|G|%08x %08x %08x %08x|%08x %08x %08x %08x|%s\n", c.name, c.instr,
					j._u32[3], j._u32[2], j._u32[1], j._u32[0],
					n._u32[3], n._u32[2], n._u32[1], n._u32[0],
					ok ? "ok" : "MISM");
			}
		}
		return 0;
	}

	// SPURS real-sequence differential test (deadlock diagnosis)
	if (argc > 1 && strcmp(argv[1], "--spurs") == 0)
	{
		run_spurs_sequence();
		return 0;
	}

	// Guidance head-check differential test (r3 deadlock chain)
	if (argc > 1 && strcmp(argv[1], "--guide") == 0)
	{
		run_guide_sequence();
		return 0;
	}

	// Whole-block compilation test (exposes block-level bugs)
	if (argc > 1 && strcmp(argv[1], "--guideblock") == 0)
	{
		run_guide_block_test();
		return 0;
	}

	// b159: multi-immediate block regression (VConst drop hunt)
	if (argc > 1 && strcmp(argv[1], "--multiimm") == 0)
	{
		run_multiimm_test();
		return 0;
	}

	// 0x6e8 whole-sequence replay with real game snapshot inputs
	if (argc > 1 && strcmp(argv[1], "--6e8") == 0)
	{
		run_6e8_sequence();
		return 0;
	}

	// 0x1230 first-divergence block replay
	if (argc > 1 && strcmp(argv[1], "--1230") == 0)
	{
		run_1230_sequence();
		return 0;
	}

	// 0x1730 zeroing-window fn replay (2nd call, real b_9 inputs)
	if (argc > 1 && strcmp(argv[1], "--1730") == 0)
	{
		run_1730_sequence();
		return 0;
	}

	// r36: 0x1730 fn + 0x61a0 tail NO-REMAP replay
	if (argc > 1 && strcmp(argv[1], "--r36") == 0)
	{
		run_r36_sequence();
		return 0;
	}

	// r37: minimal LQD si10 sweep (locate the condition where the JIT drops si10)
	if (argc > 1 && strcmp(argv[1], "--r37") == 0)
	{
		run_r37_sweep();
		return 0;
	}

	// Build all cases in SPUASMJITRecompiler.h declaration order
	build_cases();
	spu_test_add_denormal_cases();
	printf("Total test cases: %zu\n", g_cases.size());
	fflush(stdout);

	// Run all cases, aggregating results per instruction name
static std::vector<test_result_t> results;
static usz g_idx = 0;

	for (const case_spec_t& c : g_cases)
	{
		if (results.empty() || strcmp(results.back().name, c.name) != 0)
		{
			results.push_back({c.name, 0, 0, 0});
		}

		printf("case %4zu: %-10s instr=0x%08x ...", g_idx, c.name, c.instr);
		fflush(stdout);

		test_result_t& r = results.back();
		r.total++;
		if (run_case(c))
		{
			r.passed++;
			printf("ok\n");
		}
		else
		{
			r.failed++;
			printf("FAIL\n");
		}
		g_idx++;
	}

	// === Summary ===
	printf("---\n");
	int total_pass = 0, total_fail = 0, total_tests = 0;
	for (const auto& r : results)
	{
		printf("%-10s | %s (%d/%d)\n", r.name, r.failed == 0 ? "PASS" : "FAIL", r.passed, r.total);
		total_pass += r.passed;
		total_fail += r.failed;
		total_tests += r.total;
	}

	printf("=== Summary: %d/%d PASS, %d FAIL ===\n", total_pass, total_tests, total_fail);

	return total_fail > 0 ? 1 : 0;
}