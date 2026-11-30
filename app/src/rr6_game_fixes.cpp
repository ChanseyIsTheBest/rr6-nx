// rr6-nx: Ridge Racer 6's game fixes (docs/rr6-notes.md, "Game fixes"). Taken from Ridge Racer 6 Recomp by Sirhalo23
// (src/save_fixes.cpp, src/host_thread_fixes.cpp, src/fp_guard.cpp); BSD 3-Clause, notice in THIRD_PARTY_NOTICES.md.
// Each address was checked against this image: XContentCreate 0x82247E10 and XContentSetThumbnail 0x82247E40 are the import
// thunks' wrappers (`b 0x8232FEB4`, `b 0x8232FEE4`), XGetOverlappedResult 0x82247F80 reads the overlapped at r3.
//
// Save data. The game's save library understands exactly one failure from XContentCreate(OPEN_EXISTING):
// ERROR_FUNCTION_FAILED (0x65B), "no save yet"; anything else means a broken storage device and it never creates a save.
// The SDK completes a missing content open with ERROR_PATH_NOT_FOUND. And the SDK stores the save's thumbnail as
// __thumbnail.png inside the save's folder; the game takes the first file it lists there as its save data, so a
// thumbnail listed first reads as "Game Data is corrupted". rr6_save_thumbnail = true restores the SDK's behaviour.
//
// PC only: the audio worker and the graphics interrupt thread are host threads whose guest FP control word was never
// seeded; the first flush-mode toggle then unmasks every SSE exception (0xC000008F in the audio mixer). The Switch's
// exception enable bits are 0 and it needs neither (as zuma-nx found).

#include <cstdint>
#include <mutex>
#include <unordered_set>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/ui/imgui_dialog.h>

REXCVAR_DEFINE_BOOL(rr6_save_thumbnail, false, "RR6",
                    "Store the save's thumbnail picture in the save folder, as the SDK does by default. Off: the game can "
                    "mistake the picture for its save data and report the save as corrupted.");

REX_EXTERN(__imp__sub_82247E10);
REX_EXTERN(__imp__sub_82247F80);
REX_EXTERN(__imp__sub_82247E40);

namespace {
constexpr uint32_t kErrorFileNotFound = 2;
constexpr uint32_t kErrorPathNotFound = 3;
constexpr uint32_t kErrorIoIncomplete = 0x3E4;
constexpr uint32_t kErrorFunctionFailed = 0x65B;
std::mutex g_mutex;
std::unordered_set<uint32_t> g_content_opens;  // guest XOVERLAPPED addresses awaiting a result
}  // namespace

// XContentCreate(user, root_name, XCONTENT_DATA*, flags, disposition*, license_mask*, XOVERLAPPED*)
REX_HOOK_RAW(sub_82247E10) {
  if (const uint32_t overlapped = ctx.r9.u32) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_content_opens.insert(overlapped);
  }
  __imp__sub_82247E10(ctx, base);
}

// XGetOverlappedResult(XOVERLAPPED*, result*, wait)
REX_HOOK_RAW(sub_82247F80) {
  const uint32_t overlapped = ctx.r3.u32;
  __imp__sub_82247F80(ctx, base);
  const uint32_t result = ctx.r3.u32;
  if (result == kErrorIoIncomplete || !overlapped) {
    return;  // still running
  }
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_content_opens.erase(overlapped) == 0) {
      return;  // not a content open
    }
  }
  if (result == kErrorFileNotFound || result == kErrorPathNotFound) {
    REXLOG_INFO("[save] content open: not found ({}): reporting ERROR_FUNCTION_FAILED ('no save data yet')", result);
    *reinterpret_cast<rex::be<uint32_t>*>(base + overlapped) = kErrorFunctionFailed;  // XOVERLAPPED.InternalLow
    ctx.r3.u64 = kErrorFunctionFailed;
  }
}

// XContentSetThumbnail(user, XCONTENT_DATA*, image*, image_size, XOVERLAPPED*). Only the plain synchronous form is
// answered here (the only form this game uses).
REX_HOOK_RAW(sub_82247E40) {
  if (!REXCVAR_GET(rr6_save_thumbnail) && !ctx.r7.u32) {
    ctx.r3.u64 = 0;  // ERROR_SUCCESS
    return;
  }
  __imp__sub_82247E40(ctx, base);
}

// Test only (2026-11-30, GitHub issue 4: the turbo effect's old frame above 720p; the user: "you can try and hook the
// nitro"): a full nitrous gauge in every car, so a scripted race can start the nitrous with B at once (the gauge fills
// only while drifting, which a script cannot do). Found in this image: the race manager at 0x824E0BE8 (sub_82102088
// reads its car array at +1900 and their number at +1912); a car's gauge is the float at +5928, 100 a tank, at most
// 300.0 (sub_820CDD68 clamps it to the constant at 0x82001550 and makes its whole tanks, +708, from it; the nitrous
// state machine sub_820D8988 starts only with +708 > 0). Written once a UI frame by a hidden ImGui dialog made at boot
// only when the key is on (rr6::StartTestHooks): a hook on the pad read was passed by the in-place machine copies of
// both pad pollers (sub_82242590, sub_8220A4B8) on the Switch, and a thread of its own hung the Switch build at boot in
// Ryujinx. The game writes the same float on its own thread; the race only refills the gauge a frame later. Off by
// default; never in a player's toml.
REXCVAR_DEFINE_BOOL(rr6_test_full_nitro, false, "RR6",
                    "Test only: every car's nitrous gauge is kept full (three tanks), so B starts the nitrous at once. "
                    "Read at start. Never in a player's toml.");

namespace {
constexpr uint32_t kRaceManagerPtr = 0x824E0BE8;
constexpr uint32_t kManagerCars = 1900, kManagerCarCount = 1912, kCarNitroGauge = 5928;
constexpr uint32_t kGaugeFull = 0x43960000u;  // 300.0f

// The game's heap and image only (0x40000000-0x9FFFFFFF): never a physical view, whose host offset differs on Windows.
// And mapped with the access needed, by the heap's own record (the thread starts before the image is loaded).
bool GuestOk(rex::memory::Memory& memory, uint32_t va, uint32_t size, bool write) {
  if (va < 0x40000000u || va > 0xA0000000u - size)
    return false;
  for (const uint32_t at : {va, va + size - 1}) {
    rex::memory::BaseHeap* heap = memory.LookupHeap(at);
    uint32_t protect = 0;
    if (!heap || !heap->QueryProtect(at, &protect) || !(protect & rex::memory::kMemoryProtectRead) ||
        (write && !(protect & rex::memory::kMemoryProtectWrite)))
      return false;
  }
  return true;
}

uint32_t LoadBe32(const uint8_t* base, uint32_t va) { return *reinterpret_cast<const rex::be<uint32_t>*>(base + va); }

void FillNitroGauges(rex::memory::Memory& memory) {
  uint8_t* const base = memory.virtual_membase();
  if (!base || !GuestOk(memory, kRaceManagerPtr, 4, false))
    return;
  const uint32_t manager = LoadBe32(base, kRaceManagerPtr);
  if (!GuestOk(memory, manager + kManagerCars, kManagerCarCount + 4 - kManagerCars, false))
    return;
  const uint32_t count = LoadBe32(base, manager + kManagerCarCount);
  const uint32_t cars = LoadBe32(base, manager + kManagerCars);
  if (count == 0 || count > 32 || !GuestOk(memory, cars, count * 4, false))
    return;
  static uint32_t logged = 0;
  uint32_t filled = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t car = LoadBe32(base, cars + i * 4);
    if (!GuestOk(memory, car + kCarNitroGauge, 4, true))
      continue;
    *reinterpret_cast<rex::be<uint32_t>*>(base + car + kCarNitroGauge) = kGaugeFull;
    ++filled;
  }
  if (filled && logged < 4 && ++logged)
    REXLOG_INFO("[rr6] rr6_test_full_nitro: {} cars' nitrous gauges set full (manager {:08X})", filled, manager);
}
}  // namespace

namespace {
// Never drawn: its WantsFrame (asked every UI frame while no dialog before it wants one) and OnDraw (every frame one is
// drawn) each refill the gauges.
class NitroTestDialog final : public rex::ui::ImGuiDialog {
 public:
  explicit NitroTestDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}
  bool WantsFrame() const override {
    Tick();
    return false;
  }

 protected:
  void OnDraw(ImGuiIO&) override { Tick(); }

 private:
  static void Tick() {
    auto* kernel = rex::system::kernel_state();
    if (auto* memory = kernel ? kernel->memory() : nullptr)
      FillNitroGauges(*memory);
  }
};
}  // namespace

namespace rr6 {
void StartTestHooks(rex::ui::ImGuiDrawer* drawer) {
  if (!REXCVAR_GET(rr6_test_full_nitro) || !drawer)
    return;
  REXLOG_WARN("[rr6] rr6_test_full_nitro is on (a test key): every car's nitrous gauge is kept full");
  static NitroTestDialog* dialog = new NitroTestDialog(drawer);  // attached for good (its constructor adds it)
  (void)dialog;
}
}  // namespace rr6

#if !defined(__SWITCH__)
REX_EXTERN(__imp__sub_822AA050);
REX_EXTERN(__imp__sub_8225A590);

// XAudio render-driver callback (registered through XAudioRegisterRenderDriverClient).
REX_HOOK_RAW(sub_822AA050) {
  ctx.fpscr.InitHost();
  __imp__sub_822AA050(ctx, base);
}

// Graphics interrupt callback (registered through VdSetGraphicsInterruptCallback).
REX_HOOK_RAW(sub_8225A590) {
  ctx.fpscr.InitHost();
  __imp__sub_8225A590(ctx, base);
}
#endif

#ifdef _WIN32
// Safety net for the same problem elsewhere: masks the exceptions again and resumes instead of letting the process die.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>

namespace {
std::atomic<unsigned> g_fp_hits{0};

LONG CALLBACK FpGuard(EXCEPTION_POINTERS* info) {
  const DWORD code = info->ExceptionRecord->ExceptionCode;
  const bool is_fp = (code >= 0xC000008Du && code <= 0xC0000093u) || code == 0xC00002B4u || code == 0xC00002B5u;
  if (!is_fp) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  CONTEXT* c = info->ContextRecord;
  const DWORD kMaskAll = 0x1F80u;
  if ((c->MxCsr & kMaskAll) == kMaskAll) {
    return EXCEPTION_CONTINUE_SEARCH;  // exceptions already masked: not this problem
  }
  const DWORD before = c->MxCsr;
  c->MxCsr = (c->MxCsr | kMaskAll) & ~0x3Fu;
  c->FltSave.MxCsr = c->MxCsr;
  if (g_fp_hits.fetch_add(1) < 16) {
    REXLOG_ERROR("[fp guard] code {:08X} at {} thread {} mxcsr {:08X}", static_cast<unsigned>(code),
                 static_cast<void*>(info->ExceptionRecord->ExceptionAddress), static_cast<unsigned>(GetCurrentThreadId()),
                 static_cast<unsigned>(before));
  }
  return EXCEPTION_CONTINUE_EXECUTION;
}

struct FpGuardInstaller {
  FpGuardInstaller() { AddVectoredExceptionHandler(1, FpGuard); }
} g_fp_guard_installer;
}  // namespace
#endif  // _WIN32
