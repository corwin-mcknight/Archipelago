#include <kernel/testing/test_objects.h>
#include <kernel/testing/testing.h>

using namespace kernel::testing;
using namespace kernel::obj;

KTEST_MODULE_WITH_INIT("obj/object", obj_object_init);

static void obj_object_init() { register_all_test_types(); }

KTEST_CASE(obj_object_identity_and_metadata) {
    auto a = ktl::make_ref<TestObjA>();
    auto b = ktl::make_ref<TestObjA>();
    // Monotonic implies unique.
    KTEST_EXPECT_TRUE(b->id() > a->id());
    KTEST_EXPECT_TRUE(a->type_id() == TEST_TYPE_A);
    KTEST_EXPECT_TRUE(a->name() == nullptr);
    a->set_name("my_test_object");
    KTEST_EXPECT_TRUE(a->name() != nullptr);
}

KTEST_CASE(obj_object_signal_set_and_clear) {
    auto obj = ktl::make_ref<TestObjA>();
    KTEST_EXPECT_TRUE(obj->signals() == 0);
    obj->signal_set(0x01);
    obj->signal_set(0x10);
    KTEST_EXPECT_TRUE(obj->signals() == 0x11);
    obj->signal_clear(0x01);
    KTEST_EXPECT_TRUE(obj->signals() == 0x10);
}

// Boot-time registration: obj_init installs the built-in object types.
// Fork-per-test isolation makes the one-shot registration safe to run here.
KTEST(obj_init_registers_builtin_types, "obj/object") {
    kernel::obj::obj_init();
    KTEST_EXPECT_TRUE(g_type_registry.lookup(Event::TYPE_ID).has_value());
}
