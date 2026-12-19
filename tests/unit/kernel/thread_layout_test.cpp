#include <catch2/catch_test_macros.hpp>

#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <thread>
#include <type_traits>

TEST_CASE("KTHREAD critical region nesting is stored in guest byte order", "[kernel][thread]") {
  rex::system::X_KTHREAD thread{};
  STATIC_REQUIRE(offsetof(rex::system::X_KTHREAD, apc_disable_count) == 0xB0);
  --thread.apc_disable_count;
  --thread.apc_disable_count;
  const auto* bytes = reinterpret_cast<const uint8_t*>(&thread);
  REQUIRE(bytes[0xB0] == 0xFF);
  REQUIRE(bytes[0xB1] == 0xFF);
  REQUIRE(bytes[0xB2] == 0xFF);
  REQUIRE(bytes[0xB3] == 0xFE);
  REQUIRE(++thread.apc_disable_count == -1);
  REQUIRE(++thread.apc_disable_count == 0);
}

TEST_CASE("KAPC type is stored in guest byte order", "[kernel][thread]") {
  rex::system::XAPC apc{};
  apc.type = 18;
  const auto* bytes = reinterpret_cast<const uint8_t*>(&apc);
  REQUIRE(bytes[0] == 0);
  REQUIRE(bytes[1] == 18);
  REQUIRE(uint16_t(apc.type) == 18);
}

TEST_CASE("XThread names are returned as owned snapshots", "[kernel][thread]") {
  STATIC_REQUIRE(std::is_same_v<decltype(std::declval<const rex::system::XThread&>().thread_name()),
                                std::string>);
}

// Runtime and GetTestMemory each own the process-wide guest memory mapping.
// Run this integration case by itself (see unit.xthread_rename_startup).
TEST_CASE("XThread startup tolerates concurrent guest renames", "[.thread_name_integration]") {
  using rex::X_STATUS;
  rex::InitLogging();
  rex::Runtime runtime(std::filesystem::path{});
  rex::RuntimeConfig config;
  config.tool_mode = true;
  REQUIRE(runtime.Setup(std::move(config)) == X_STATUS_SUCCESS);

  std::atomic<bool> started{false}, finish{false};
  rex::system::object_ref<rex::system::XHostThread> worker(new rex::system::XHostThread(
      runtime.kernel_state(), 16 * 1024, 0, [&] {
        started = true;
        while (!finish.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        return 0;
      }));
  constexpr std::string_view kFirst = "first worker name long enough to allocate";
  constexpr std::string_view kSecond = "second worker name long enough to allocate";
  worker->set_name(kFirst);
  std::jthread renamer([&](std::stop_token stop) {
    while (!stop.stop_requested()) {
      worker->set_name(kFirst);
      worker->set_name(kSecond);
    }
  });
  const auto status = worker->Create();
  bool coherent = true;
  if (XSUCCEEDED(status)) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!started && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 128; ++i) {
      const auto name = worker->thread_name();
      coherent &= name.starts_with(kFirst) || name.starts_with(kSecond);
    }
  }
  renamer.request_stop();
  renamer.join();
  worker->set_name("final worker name");
  const std::string final_name = worker->thread_name();
  finish.store(true, std::memory_order_release);
  REQUIRE(status == X_STATUS_SUCCESS);
  REQUIRE(rex::thread::Wait(worker->thread(), false, std::chrono::seconds(5)) ==
          rex::thread::WaitResult::kSuccess);
  CHECK(started.load());
  CHECK(coherent);
  CHECK(final_name.starts_with("final worker name"));
  CHECK(worker->thread_name() == final_name);
}

TEST_CASE("Kernel APC polling handles empty, disabled and pending guest lists",
          "[.thread_apc_integration]") {
  using namespace rex::system;
  using rex::X_STATUS;
  rex::InitLogging();
  rex::Runtime runtime(std::filesystem::path{});
  rex::RuntimeConfig config;
  config.tool_mode = true;
  REQUIRE(runtime.Setup(std::move(config)) == X_STATUS_SUCCESS);
  auto* memory = runtime.memory();
  const uint32_t apc_address = memory->SystemHeapAlloc(sizeof(XAPC));
  REQUIRE(apc_address != 0);
  auto* apc = memory->TranslateVirtual<XAPC*>(apc_address);
  std::memset(apc, 0, sizeof(*apc));

  // The worker stays suspended while the fixture inspects and changes its
  // guest list, so no APC can be delivered concurrently with this setup.
  object_ref<XHostThread> worker(new XHostThread(
      runtime.kernel_state(), 16 * 1024, X_CREATE_SUSPENDED, [] { return 0; }));
  REQUIRE(worker->Create() == X_STATUS_SUCCESS);
  auto* kthread = worker->guest_object<X_KTHREAD>();
  auto* pcr = memory->TranslateVirtual<X_KPCR*>(worker->pcr_ptr());
  pcr->current_irql = 0;
  CHECK_FALSE(worker->HasDeliverableKernelApc());

  kthread->apc_lists[1].InsertTail(apc, memory);
  CHECK_FALSE(worker->HasDeliverableKernelApc());
  util::XeRemoveEntryList(&apc->list_entry, memory);

  kthread->apc_lists[0].InsertTail(apc, memory);
  CHECK(worker->HasDeliverableKernelApc());
  kthread->apc_disable_count = -1;
  CHECK_FALSE(worker->HasDeliverableKernelApc());
  kthread->apc_disable_count = 0;
  pcr->current_irql = 1;
  CHECK_FALSE(worker->HasDeliverableKernelApc());
  pcr->current_irql = 0;
  kthread->executing_kernel_apc = 1;
  CHECK_FALSE(worker->HasDeliverableKernelApc());
  kthread->executing_kernel_apc = 0;
  CHECK(worker->HasDeliverableKernelApc());
  util::XeRemoveEntryList(&apc->list_entry, memory);
  CHECK_FALSE(worker->HasDeliverableKernelApc());

  memory->SystemHeapFree(apc_address);
  CHECK(worker->Resume() == X_STATUS_SUCCESS);
  CHECK(rex::thread::Wait(worker->thread(), false, std::chrono::seconds(5)) ==
        rex::thread::WaitResult::kSuccess);
}
