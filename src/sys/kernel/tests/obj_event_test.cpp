#include <kernel/testing/test_objects.h>
#include <kernel/testing/testing.h>

using namespace kernel::testing;
using namespace kernel::obj;

KTEST_MODULE_WITH_INIT("obj/event", obj_event_init);

static void obj_event_init() { register_all_test_types(); }

// A signal belongs to the shared object and outlives the handle that set it.
KTEST_CASE(obj_event_duplicate_survives_close) {
    HandleTable table;
    auto before = g_type_registry.live_count(Event::TYPE_ID);
    KTEST_UNWRAP(id, table.emplace<Event>(RIGHT_READ | RIGHT_SIGNAL | RIGHT_DUPLICATE));
    KTEST_UNWRAP(alias, table.duplicate(id, RIGHT_READ));
    {
        KTEST_UNWRAP(event, table.get<Event>(id, RIGHT_SIGNAL));
        event->signal_set(0x05);
    }
    KTEST_REQUIRE_TRUE(table.close(id).is_ok());
    KTEST_EXPECT_EQUAL(g_type_registry.live_count(Event::TYPE_ID), before + 1);
    {
        KTEST_UNWRAP(event, table.get<Event>(alias, RIGHT_READ));
        KTEST_EXPECT_EQUAL(event->signals(), 0x05u);
    }
    KTEST_REQUIRE_TRUE(table.close(alias).is_ok());
    KTEST_EXPECT_EQUAL(g_type_registry.live_count(Event::TYPE_ID), before);
}
