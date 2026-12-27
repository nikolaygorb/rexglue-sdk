/**
 * Unit tests for kernel object system (XObject and ObjectTable)
 *
 * Tests handle management, reference counting, and name mapping.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/logging.h>
#include <rex/system/util/object_table.h>
#include <rex/system/xobject.h>
#include <rex/system/xenumerator.h>
#include <rex/kernel/xam/private.h>

#include <atomic>
#include <thread>
#include <vector>

using namespace rex;
using namespace rex::system;
using namespace rex::system::util;

// =============================================================================
// Test Fixtures and Helpers
// =============================================================================

// Minimal XObject subclass for testing
class TestObject : public XObject {
 public:
  static constexpr Type kObjectType = Type::Undefined;

  TestObject() : XObject(Type::Undefined) {}
  using XObject::set_name;

  // Track destructor calls for leak detection
  static int destructor_count;
  ~TestObject() override { destructor_count++; }
};

int TestObject::destructor_count = 0;
void InitTestLogging();

TEST_CASE("Informational NT statuses succeed; warnings and errors fail", "[kernel][status]") {
  CHECK(XSUCCEEDED(X_STATUS_SUCCESS));
  CHECK(XSUCCEEDED(X_STATUS_OBJECT_NAME_EXISTS));
  CHECK(XSUCCEEDED(X_STATUS_TIMER_RESUME_IGNORED));
  CHECK(XFAILED(X_STATUS_BUFFER_OVERFLOW));
  CHECK(XFAILED(X_STATUS_INVALID_HANDLE));
}

TEST_CASE("OBJ_OPENIF opens an independent slot and preserves collision semantics",
          "[kernel][object_table]") {
  InitTestLogging();
  ObjectTable table;
  auto object = object_ref<TestObject>(new TestObject());
  object->set_name("NamedObject");
  X_HANDLE first = 0, opened = 0;
  REQUIRE(table.AddHandle(object.get(), &first) == X_STATUS_SUCCESS);
  REQUIRE(table.AddNameMapping(object->name(), first) == X_STATUS_SUCCESS);
  CHECK(table.OpenNamedHandle("namedobject", XObject::Type::Undefined, false, &opened) ==
        X_STATUS_OBJECT_NAME_COLLISION);
  CHECK(opened == 0);
  CHECK(table.OpenNamedHandle("namedobject", XObject::Type::Event, true, &opened) ==
        X_STATUS_OBJECT_TYPE_MISMATCH);
  CHECK(opened == 0);
  REQUIRE(table.OpenNamedHandle("NAMEDOBJECT", XObject::Type::Undefined, true, &opened) ==
          X_STATUS_OBJECT_NAME_EXISTS);
  REQUIRE(opened != first);
  REQUIRE(table.ReleaseHandle(first) == X_STATUS_SUCCESS);
  CHECK_FALSE(table.LookupObject<XObject>(first));
  CHECK(table.LookupObject<XObject>(opened).get() == object.get());
  X_HANDLE third = 0;
  REQUIRE(table.OpenNamedHandle("NamedObject", XObject::Type::Undefined, true, &third) ==
          X_STATUS_OBJECT_NAME_EXISTS);
  CHECK(third != opened);
  CHECK(table.ReleaseHandle(opened) == X_STATUS_SUCCESS);
  CHECK(table.ReleaseHandle(third) == X_STATUS_SUCCESS);
  CHECK(table.OpenNamedHandle("NamedObject", XObject::Type::Undefined, true, &opened) ==
        X_STATUS_OBJECT_NAME_NOT_FOUND);
}

TEST_CASE("Kernel object names accept legacy guest ANSI bytes", "[kernel][object_table]") {
  InitTestLogging();
  ObjectTable table;
  auto object = object_ref<TestObject>(new TestObject());
  object->set_name("Caf\xE9");
  X_HANDLE handle = 0, found = 0;
  REQUIRE(table.AddHandle(object.get(), &handle) == X_STATUS_SUCCESS);
  REQUIRE(table.AddNameMapping(object->name(), handle) == X_STATUS_SUCCESS);
  CHECK(table.AddNameMapping("CAF\xC3\xA9", handle) == X_STATUS_OBJECT_NAME_COLLISION);
  REQUIRE(table.GetObjectByName("CAF\xC3\xA9", &found) == X_STATUS_SUCCESS);
  CHECK(found == handle);
  REQUIRE(table.ReleaseHandle(found) == X_STATUS_SUCCESS);
  REQUIRE(table.ReleaseHandle(handle) == X_STATUS_SUCCESS);
  CHECK(table.GetObjectByName("Caf\xE9", &found) == X_STATUS_OBJECT_NAME_NOT_FOUND);
}

TEST_CASE("Private enumerator lookup returns Win32 status and retains the handle", "[kernel]") {
  InitTestLogging();
  ObjectTable table;
  rex::be<uint32_t> body = 0xDEADBEEF;
  using rex::kernel::xam::GetPrivateEnumStructureFromHandle;
  CHECK(GetPrivateEnumStructureFromHandle(table, 0, &body) == X_ERROR_INVALID_HANDLE);
  CHECK(uint32_t(body) == 0xDEADBEEF);
  auto enumerator = object_ref<XStaticUntypedEnumerator>(new XStaticUntypedEnumerator(nullptr, 1, 4));
  X_HANDLE handle = 0;
  REQUIRE(table.AddHandle(enumerator.get(), &handle) == X_STATUS_SUCCESS);
  CHECK(GetPrivateEnumStructureFromHandle(table, handle, &body) == X_ERROR_SUCCESS);
  CHECK(uint32_t(body) == 0);
  REQUIRE(table.ReleaseHandle(handle) == X_STATUS_SUCCESS);
  CHECK(table.LookupObject<XEnumerator>(handle));
  REQUIRE(table.ReleaseHandle(handle) == X_STATUS_SUCCESS);
  CHECK_FALSE(table.LookupObject<XEnumerator>(handle));
}

// Reset destructor count before each test
struct DestructorCountReset {
  DestructorCountReset() { TestObject::destructor_count = 0; }
};

// Initialize logging once
void InitTestLogging() {
  static bool initialized = false;
  if (!initialized) {
    rex::InitLogging();
    initialized = true;
  }
}

// =============================================================================
// object_ref Smart Pointer Tests
// =============================================================================

TEST_CASE("object_ref default construction is null", "[kernel][object_ref]") {
  InitTestLogging();
  object_ref<TestObject> ref;

  CHECK(ref.get() == nullptr);
  CHECK(!ref);
  CHECK(ref == nullptr);
}

TEST_CASE("object_ref construction from raw pointer", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();
  // Object starts with ref count of 1 from constructor

  {
    object_ref<TestObject> ref(obj);
    CHECK(ref.get() == obj);
    CHECK(ref);
    CHECK(ref != nullptr);
  }
  // Destructor should release, destroying object
  CHECK(TestObject::destructor_count == 1);
}

TEST_CASE("object_ref copy construction retains", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();

  {
    object_ref<TestObject> ref1(obj);
    {
      object_ref<TestObject> ref2(ref1);  // Copy - should retain
      CHECK(ref1.get() == ref2.get());
      CHECK(TestObject::destructor_count == 0);  // Still alive
    }
    // ref2 destroyed, but ref1 still holds
    CHECK(TestObject::destructor_count == 0);
  }
  // Both refs destroyed
  CHECK(TestObject::destructor_count == 1);
}

TEST_CASE("object_ref move construction transfers ownership", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();

  {
    object_ref<TestObject> ref1(obj);
    object_ref<TestObject> ref2(std::move(ref1));

    CHECK(ref1.get() == nullptr);  // Moved from
    CHECK(ref2.get() == obj);
    CHECK(TestObject::destructor_count == 0);
  }
  CHECK(TestObject::destructor_count == 1);
}

TEST_CASE("object_ref copy assignment retains", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();

  {
    object_ref<TestObject> ref1(obj);
    object_ref<TestObject> ref2;

    ref2 = ref1;  // Copy assign
    CHECK(ref1.get() == ref2.get());
    CHECK(TestObject::destructor_count == 0);
  }
  CHECK(TestObject::destructor_count == 1);
}

TEST_CASE("object_ref move assignment transfers ownership", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();

  {
    object_ref<TestObject> ref1(obj);
    object_ref<TestObject> ref2;

    ref2 = std::move(ref1);
    CHECK(ref1.get() == nullptr);
    CHECK(ref2.get() == obj);
  }
  CHECK(TestObject::destructor_count == 1);
}

TEST_CASE("object_ref reset releases reference", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();

  object_ref<TestObject> ref(obj);
  CHECK(TestObject::destructor_count == 0);

  ref.reset();
  CHECK(ref.get() == nullptr);
  CHECK(TestObject::destructor_count == 1);
}

TEST_CASE("object_ref release returns pointer without destroying", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();

  object_ref<TestObject> ref(obj);
  auto* released = ref.release();

  CHECK(released == obj);
  CHECK(ref.get() == nullptr);
  CHECK(TestObject::destructor_count == 0);  // Not destroyed

  // Clean up manually
  released->Release();
  CHECK(TestObject::destructor_count == 1);
}

TEST_CASE("retain_object helper retains and wraps", "[kernel][object_ref]") {
  InitTestLogging();
  DestructorCountReset reset;

  auto* obj = new TestObject();
  // obj has ref count 1

  {
    auto ref = retain_object(obj);  // Should retain, ref count now 2
    CHECK(ref.get() == obj);
  }
  // ref destroyed, ref count back to 1
  CHECK(TestObject::destructor_count == 0);

  obj->Release();  // Final release
  CHECK(TestObject::destructor_count == 1);
}

// =============================================================================
// ObjectTable Handle Allocation Tests
// =============================================================================

TEST_CASE("ObjectTable AddHandle allocates valid handle", "[kernel][object_table]") {
  InitTestLogging();
  DestructorCountReset reset;

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  X_STATUS status = table.AddHandle(obj, &handle);

  CHECK(status == X_STATUS_SUCCESS);
  CHECK(handle != 0);
  CHECK(handle >= XObject::kHandleBase);  // 0xF8000000

  // Handle should be in object's handle list
  CHECK(obj->handles().size() == 1);
  CHECK(obj->handles()[0] == handle);

  table.Reset();
}

TEST_CASE("ObjectTable first handle is slot 1 not 0", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  // First handle should be slot 1: kHandleBase + (1 << 2) = 0xF8000004
  CHECK(handle == XObject::kHandleBase + 4);

  table.Reset();
}

TEST_CASE("ObjectTable hands out slots round-robin", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  X_HANDLE h1 = 0, h2 = 0, h3 = 0, h4 = 0;
  table.AddHandle(new TestObject(), &h1);
  table.AddHandle(new TestObject(), &h2);
  table.AddHandle(new TestObject(), &h3);
  CHECK(h2 == h1 + 4);
  CHECK(h3 == h2 + 4);

  // A just-closed slot is not handed out again at once.
  REQUIRE(table.ReleaseHandle(h1) == X_STATUS_SUCCESS);
  table.AddHandle(new TestObject(), &h4);
  CHECK(h4 == h3 + 4);

  table.Reset();
}

TEST_CASE("ObjectTable multiple objects get unique handles", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj1 = new TestObject();
  auto* obj2 = new TestObject();
  auto* obj3 = new TestObject();

  X_HANDLE h1 = 0, h2 = 0, h3 = 0;
  table.AddHandle(obj1, &h1);
  table.AddHandle(obj2, &h2);
  table.AddHandle(obj3, &h3);

  CHECK(h1 != h2);
  CHECK(h2 != h3);
  CHECK(h1 != h3);

  // Handles increment by 4 (slot << 2)
  CHECK(h2 == h1 + 4);
  CHECK(h3 == h2 + 4);

  table.Reset();
}

// =============================================================================
// ObjectTable Handle Lookup Tests
// =============================================================================

TEST_CASE("ObjectTable LookupObject finds object by handle", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  auto found = table.LookupObject<XObject>(handle);
  CHECK(found.get() == obj);

  table.Reset();
}

TEST_CASE("ObjectTable LookupObject returns null for invalid handle", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;

  auto found = table.LookupObject<XObject>(0xF8001234);
  CHECK(found.get() == nullptr);
}

TEST_CASE("ObjectTable LookupObject returns null for handle 0", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;

  auto found = table.LookupObject<XObject>(0);
  CHECK(found.get() == nullptr);
}

// =============================================================================
// ObjectTable Handle Reference Counting Tests
// =============================================================================

TEST_CASE("ObjectTable RetainHandle increments ref count", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  X_STATUS status = table.RetainHandle(handle);
  CHECK(status == X_STATUS_SUCCESS);

  // Need two releases to remove
  table.ReleaseHandle(handle);
  auto still_there = table.LookupObject<XObject>(handle);
  CHECK(still_there.get() == obj);

  table.ReleaseHandle(handle);  // This should remove it

  table.Reset();
}

TEST_CASE("ObjectTable ReleaseHandle removes at zero refs", "[kernel][object_table]") {
  InitTestLogging();
  DestructorCountReset reset;

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  X_STATUS status = table.ReleaseHandle(handle);
  CHECK(status == X_STATUS_SUCCESS);

  // Handle should be gone
  auto found = table.LookupObject<XObject>(handle);
  CHECK(found.get() == nullptr);

  table.Reset();
}

TEST_CASE("ObjectTable ReleaseHandle on invalid handle returns error", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;

  X_STATUS status = table.ReleaseHandle(0xF8001234);
  CHECK(status == X_STATUS_INVALID_HANDLE);
}

TEST_CASE("ObjectTable DuplicateHandle creates new handle for same object",
          "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE h1 = 0, h2 = 0;
  table.AddHandle(obj, &h1);
  table.DuplicateHandle(h1, &h2);

  CHECK(h1 != h2);

  // Both handles refer to same object
  auto found1 = table.LookupObject<XObject>(h1);
  auto found2 = table.LookupObject<XObject>(h2);
  CHECK(found1.get() == obj);
  CHECK(found2.get() == obj);

  // Object should have both handles
  CHECK(obj->handles().size() == 2);

  table.Reset();
}

// =============================================================================
// ObjectTable Handle Release Tests
// =============================================================================

TEST_CASE("ObjectTable ReleaseHandle removes handle from table", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  // ReleaseHandle decrements ref count; at 0 it removes the handle
  X_STATUS status = table.ReleaseHandle(handle);
  CHECK(status == X_STATUS_SUCCESS);

  auto found = table.LookupObject<XObject>(handle);
  CHECK(found.get() == nullptr);

  table.Reset();
}

TEST_CASE("ObjectTable ReleaseHandle updates object's handle list", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();
  obj->Retain();  // Keep alive after table releases

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);
  CHECK(obj->handles().size() == 1);

  table.ReleaseHandle(handle);
  CHECK(obj->handles().empty());

  obj->Release();
  table.Reset();
}

// =============================================================================
// ObjectTable Name Mapping Tests
// =============================================================================

TEST_CASE("ObjectTable AddNameMapping registers name", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  X_STATUS status = table.AddNameMapping("TestName", handle);
  CHECK(status == X_STATUS_SUCCESS);

  table.Reset();
}

TEST_CASE("ObjectTable duplicate name returns collision", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj1 = new TestObject();
  auto* obj2 = new TestObject();

  X_HANDLE h1 = 0, h2 = 0;
  table.AddHandle(obj1, &h1);
  table.AddHandle(obj2, &h2);

  CHECK(table.AddNameMapping("SharedName", h1) == X_STATUS_SUCCESS);
  CHECK(table.AddNameMapping("SharedName", h2) == X_STATUS_OBJECT_NAME_COLLISION);

  table.Reset();
}

TEST_CASE("ObjectTable name stays while another handle of the object lives",
          "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();
  obj->Retain();  // Keep alive after table releases
  obj->set_name("TestName");

  X_HANDLE h1 = 0, h2 = 0;
  table.AddHandle(obj, &h1);
  table.DuplicateHandle(h1, &h2);
  table.AddNameMapping("TestName", h1);

  // Closing the named handle moves the name to the other one.
  CHECK(table.RemoveHandle(h1) == X_STATUS_SUCCESS);
  X_HANDLE found = 0;
  CHECK(table.GetObjectByName("TestName", &found) == X_STATUS_SUCCESS);
  CHECK(found == h2);
  // The lookup's reference is on the name's handle.
  CHECK(table.ReleaseHandle(h2) == X_STATUS_SUCCESS);
  CHECK(table.LookupObject<XObject>(h2).get() == obj);

  CHECK(table.RemoveHandle(h2) == X_STATUS_SUCCESS);
  CHECK(table.GetObjectByName("TestName", &found) == X_STATUS_OBJECT_NAME_NOT_FOUND);

  obj->Release();
  table.Reset();
}

TEST_CASE("ObjectTable name collision is case-insensitive", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj1 = new TestObject();
  auto* obj2 = new TestObject();

  X_HANDLE h1 = 0, h2 = 0;
  table.AddHandle(obj1, &h1);
  table.AddHandle(obj2, &h2);

  CHECK(table.AddNameMapping("TestName", h1) == X_STATUS_SUCCESS);
  // Different case should still collide
  CHECK(table.AddNameMapping("testname", h2) == X_STATUS_OBJECT_NAME_COLLISION);
  CHECK(table.AddNameMapping("TESTNAME", h2) == X_STATUS_OBJECT_NAME_COLLISION);

  table.Reset();
}

TEST_CASE("ObjectTable GetObjectByName returns not found for missing name",
          "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;

  X_HANDLE found = 0;
  X_STATUS status = table.GetObjectByName("DoesNotExist", &found);
  CHECK(status == X_STATUS_OBJECT_NAME_NOT_FOUND);
  CHECK(found == X_INVALID_HANDLE_VALUE);
}

TEST_CASE("ObjectTable RemoveNameMapping clears name", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();

  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);
  table.AddNameMapping("TempName", handle);

  table.RemoveNameMapping("TempName");

  X_HANDLE found = 0;
  CHECK(table.GetObjectByName("TempName", &found) == X_STATUS_OBJECT_NAME_NOT_FOUND);

  table.Reset();
}

// =============================================================================
// ObjectTable Reset and Bulk Operations
// =============================================================================

TEST_CASE("ObjectTable Reset releases all objects", "[kernel][object_table]") {
  InitTestLogging();
  DestructorCountReset reset;

  ObjectTable table;
  auto* obj1 = new TestObject();
  auto* obj2 = new TestObject();
  auto* obj3 = new TestObject();

  table.AddHandle(obj1, nullptr);
  table.AddHandle(obj2, nullptr);
  table.AddHandle(obj3, nullptr);

  // Objects have ref count 2: 1 from new, 1 from AddHandle's Retain
  // Release our initial ref so table owns them exclusively
  obj1->Release();
  obj2->Release();
  obj3->Release();

  CHECK(TestObject::destructor_count == 0);

  table.Reset();

  // Now Reset's Release brings ref count from 1 to 0, destroying them
  CHECK(TestObject::destructor_count == 3);
}

TEST_CASE("ObjectTable GetAllObjects returns all objects", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj1 = new TestObject();
  auto* obj2 = new TestObject();

  table.AddHandle(obj1, nullptr);
  table.AddHandle(obj2, nullptr);

  auto all = table.GetAllObjects();
  CHECK(all.size() == 2);

  table.Reset();
}

TEST_CASE("ObjectTable RemoveHandle while another thread grows the table",
          "[kernel][object_table]") {
  InitTestLogging();
  DestructorCountReset reset;

  ObjectTable table;
  // The first growth makes the table 16384 entries; this many handles move it
  // twice more (Resize reallocates and frees the old table).
  constexpr int kGrowHandles = 40000;
  std::atomic<bool> growing{true};

  std::thread grower([&] {
    for (int i = 0; i < kGrowHandles; ++i) {
      auto* obj = new TestObject();
      table.AddHandle(obj, nullptr);
      obj->Release();  // The table holds the only reference.
    }
    growing = false;
  });

  // RemoveHandle must not hold an entry pointer into a table that a Resize
  // on the other thread frees.
  int removed = 0;
  while (growing || removed == 0) {
    auto* obj = new TestObject();
    X_HANDLE handle = 0;
    REQUIRE(table.AddHandle(obj, &handle) == X_STATUS_SUCCESS);
    obj->Release();
    REQUIRE(table.RemoveHandle(handle) == X_STATUS_SUCCESS);
    ++removed;
  }
  grower.join();

  CHECK(TestObject::destructor_count == removed);
  CHECK(table.GetAllObjects().size() == size_t(kGrowHandles));

  table.Reset();
  CHECK(TestObject::destructor_count == removed + kGrowHandles);
}

// =============================================================================
// TODO: Tests requiring kernel integration
// =============================================================================

// TODO: Test handle 0xFFFFFFFF (CurrentProcess) - requires full KernelState
// TODO: Test handle 0xFFFFFFFE (CurrentThread) - requires XThread integration
// TODO: Test GetObjectsByType<T>() with real typed objects
// TODO: Test GetObjectByName with existing object - requires kernel_state for RetainHandle
// TODO: Test case-insensitive name lookup via GetObjectByName

// =============================================================================
// ObjectTable guest opens of title-typed objects (canary 291f0c9be)
// =============================================================================

TEST_CASE("ObjectTable untracked opens keep reference-based closing", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();
  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  REQUIRE(table.OpenGuestHandle(handle, obj, false) == X_STATUS_SUCCESS);
  int32_t count = 0;
  uint64_t generation = 0;
  REQUIRE(table.ClaimGuestClose(handle, obj, &count, &generation) == X_STATUS_SUCCESS);
  CHECK(count == -1);
  CHECK(table.ReleaseHandleOf(handle, obj, generation) == X_STATUS_SUCCESS);
  // The table's own reference is left.
  CHECK(table.LookupObject<XObject>(handle).get() == obj);

  table.Reset();
}

TEST_CASE("ObjectTable counts guest opens for the close procedure", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();
  X_HANDLE handle = 0;
  table.AddHandle(obj, &handle);

  REQUIRE(table.OpenGuestHandle(handle, obj) == X_STATUS_SUCCESS);
  REQUIRE(table.OpenGuestHandle(handle, obj) == X_STATUS_SUCCESS);

  int32_t count = 0;
  uint64_t generation = 0;
  REQUIRE(table.ClaimGuestClose(handle, obj, &count, &generation) == X_STATUS_SUCCESS);
  CHECK(count == 2);
  // A release with another generation is refused.
  CHECK(table.ReleaseHandleOf(handle, obj, generation + 1) == X_STATUS_INVALID_HANDLE);
  CHECK(table.ReleaseHandleOf(handle, obj, generation) == X_STATUS_SUCCESS);

  REQUIRE(table.ClaimGuestClose(handle, obj, &count, &generation) == X_STATUS_SUCCESS);
  CHECK(count == 1);
  CHECK(table.ReleaseHandleOf(handle, obj, generation) == X_STATUS_SUCCESS);

  // Every guest open is closed: the handle is gone for the guest, although
  // the table's reference still holds the slot.
  CHECK(table.LookupObject<XObject>(handle).get() == nullptr);
  CHECK(table.ClaimGuestClose(handle, obj, &count, &generation) == X_STATUS_INVALID_HANDLE);

  table.Reset();
}

TEST_CASE("ObjectTable duplicate of a tracked handle adds one open", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();
  X_HANDLE handle = 0, duplicate = 0;
  table.AddHandle(obj, &handle);
  REQUIRE(table.OpenGuestHandle(handle, obj) == X_STATUS_SUCCESS);
  REQUIRE(table.DuplicateHandle(handle, &duplicate) == X_STATUS_SUCCESS);
  CHECK(duplicate != handle);

  int32_t count = 0;
  uint64_t generation = 0;
  REQUIRE(table.ClaimGuestClose(duplicate, obj, &count, &generation) == X_STATUS_SUCCESS);
  CHECK(count == 2);  // both slots' opens
  CHECK(table.ReleaseHandleOf(duplicate, obj, generation) == X_STATUS_SUCCESS);
  CHECK(table.LookupObject<XObject>(duplicate).get() == nullptr);
  CHECK(table.LookupObject<XObject>(handle).get() == obj);

  table.Reset();
}

TEST_CASE("ObjectTable native handles follow the object's handles", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* obj = new TestObject();
  X_HANDLE first = 0, second = 0;
  table.AddHandle(obj, &first);
  table.AddNativeHandle(obj->guest_object(), first);
  CHECK(table.LookupNativeHandle(obj->guest_object()) == first);

  table.DuplicateHandle(first, &second);
  // The first handle goes: the native lookup moves to the one left.
  CHECK(table.ReleaseHandle(first) == X_STATUS_SUCCESS);
  CHECK(table.LookupNativeHandle(obj->guest_object()) == second);
  // The last one goes: nothing is left to find.
  CHECK(table.ReleaseHandle(second) == X_STATUS_SUCCESS);
  CHECK(table.LookupNativeHandle(obj->guest_object()) == 0);

  table.Reset();
}

// A host object: the loader's or the runtime's (xenia-edge 672bc8b81).
class HostTestObject : public XObject {
 public:
  static constexpr Type kObjectType = Type::Undefined;
  HostTestObject() : XObject(Type::Undefined) { host_object_ = true; }
};

TEST_CASE("ObjectTable host objects stay out of the guest numbering", "[kernel][object_table]") {
  InitTestLogging();

  ObjectTable table;
  auto* host = new HostTestObject();
  auto* guest = new TestObject();
  X_HANDLE host_handle = 0, guest_handle = 0, duplicate = 0;
  table.AddHandle(host, &host_handle);
  table.AddHandle(guest, &guest_handle);

  CHECK(XObject::is_handle_host_object(host_handle));
  // The title's first handle is still the first guest slot.
  CHECK(guest_handle == XObject::kHandleBase + 4);
  CHECK(table.LookupObject<XObject>(host_handle).get() == host);

  // A handle handed to the guest is a guest one.
  REQUIRE(table.DuplicateHandle(host_handle, &duplicate) == X_STATUS_SUCCESS);
  CHECK_FALSE(XObject::is_handle_host_object(duplicate));
  CHECK(table.LookupObject<XObject>(duplicate).get() == host);

  table.Reset();
}
