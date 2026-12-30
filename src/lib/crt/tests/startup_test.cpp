#include <elf/run.h>
#include <kernel/testing/testing.h>
#include <startup.h>

KTEST_MODULE("userspace/startup");

KTEST_CASE(executor_accepts_only_directory_streams_and_string_inputs) {
    startup packet;
    startup_init(&packet);
    auto& record = packet.record;
    auto accepts = [&] { return executor::valid_inputs(record, record.size, record.handle_count); };
    KTEST_EXPECT_FALSE(accepts());
    KTEST_REQUIRE_TRUE(startup_directory(&packet, "/", 5));
    KTEST_REQUIRE_TRUE(startup_add_string(&packet, "a"));
    KTEST_EXPECT_TRUE(accepts());
    KTEST_EXPECT_FALSE(executor::valid_inputs(record, record.size, record.handle_count + 1));
    KTEST_EXPECT_FALSE(executor::valid_inputs(record, record.size - 1, record.handle_count));
    KTEST_REQUIRE_TRUE(startup_attach(&packet, &record.input, 6));
    KTEST_REQUIRE_TRUE(startup_attach(&packet, &record.output, 7));
    KTEST_REQUIRE_TRUE(startup_attach(&packet, &record.diagnostic, 8));
    KTEST_EXPECT_TRUE(accepts());
    startup_init(&packet);
    KTEST_REQUIRE_TRUE(startup_directory(&packet, "/boot", 9));
    const auto directory = packet;
    KTEST_REQUIRE_TRUE(startup_attach(&packet, &record.view, 10));
    KTEST_EXPECT_FALSE(accepts());
    packet = directory;
    KTEST_REQUIRE_TRUE(startup_add_argument(&packet, 10));
    KTEST_EXPECT_FALSE(accepts());
    packet = directory;
    KTEST_REQUIRE_TRUE(startup_endow(&packet, "extra", 10));
    KTEST_EXPECT_FALSE(accepts());
}

KTEST_CASE(startup_mixed_values_survive_transport) {
    startup s;
    startup_init(&s);
    KTEST_EXPECT_TRUE(startup_valid(&s.record, s.record.size));
    KTEST_EXPECT_FALSE(startup_directory(&s, "relative", 8));
    KTEST_EXPECT_TRUE(startup_directory(&s, "/boot", 8));
    KTEST_EXPECT_TRUE(startup_attach(&s, &s.record.view, 9));
    KTEST_EXPECT_FALSE(startup_attach(&s, &s.record.view, 99));
    KTEST_EXPECT_TRUE(startup_add_string(&s, ""));
    KTEST_EXPECT_TRUE(startup_add_argument(&s, 12));
    KTEST_EXPECT_TRUE(startup_add_string(&s, "🦩"));
    KTEST_EXPECT_FALSE(startup_add_argument(&s, 12));
    KTEST_EXPECT_TRUE(startup_endow(&s, "camera", 11));
    KTEST_EXPECT_FALSE(startup_endow(&s, "camera", 13));
    KTEST_EXPECT_TRUE(startup_attach(&s, &s.record.output, 17));
    KTEST_EXPECT_FALSE(startup_valid(&s.record, s.record.size));
    KTEST_EXPECT_TRUE(startup_attach(&s, &s.record.diagnostic, 20));
    startup copy{};
    __builtin_memcpy(&copy.record, &s.record, s.record.size);
    KTEST_REQUIRE_TRUE(startup_valid(&copy.record, s.record.size));
    for (size_t i = 0; i < s.record.handle_count; ++i) { copy.handles[i] = 100 + i; }
    KTEST_EXPECT_EQUAL(startup_named(&copy, "camera"), 103u);
    KTEST_EXPECT_EQUAL(startup_named(&copy, "missing"), STARTUP_NONE);
    KTEST_EXPECT_EQUAL(startup_handle(&copy, copy.record.arguments[1].slot), 102u);
    KTEST_EXPECT_EQUAL(startup_handle(&copy, copy.record.input), STARTUP_NONE);
    KTEST_EXPECT_TRUE(!startup_argument(&copy, 1) && !startup_argument(&copy, 3));
    KTEST_EXPECT_EQUAL(*startup_argument(&copy, 0), 0);
    KTEST_EXPECT_TRUE(__builtin_strcmp(startup_argument(&copy, 2), "🦩") == 0);
}

KTEST_CASE(startup_rejects_malformed_records) {
    startup s;
    startup_init(&s);
    const char* invalid[] = {
        "\x80", "\xc0\x81", "\xe0\x80\x80",    "\xed\xa0\x80", "\xf0\x80\x80\x80", "\xf4\x90\x80\x80",
        "\xc2", "\xc2!",    "\xf5\x80\x80\x80"};
    for (auto text : invalid) { KTEST_EXPECT_FALSE(startup_add_string(&s, text)); }
    KTEST_REQUIRE_TRUE(startup_directory(&s, "/", 0));
    KTEST_REQUIRE_TRUE(startup_add_string(&s, "valid string"));
    KTEST_REQUIRE_TRUE(startup_endow(&s, "a", 1) && startup_endow(&s, "b", 2));
    auto& r = s.record;
    KTEST_REQUIRE_TRUE(startup_valid(&r, r.size));
    for (size_t i = 0; i < r.size; ++i) { KTEST_EXPECT_FALSE(startup_valid(&r, i)); }
    uint16_t* fields[] = {&r.version,
                          &r.size,
                          &r.argument_count,
                          &r.handle_count,
                          &r.endowment_count,
                          &r.directory,
                          &r.arguments[0].tag,
                          &r.arguments[0].text.offset,
                          &r.arguments[0].text.length,
                          &r.endowments[1].slot};
    for (auto* value : fields) {
        const auto old = *value;
        *value         = UINT16_MAX;
        KTEST_EXPECT_FALSE(startup_valid(&r, r.size));
        *value = old;
    }
    r.endowments[1].slot = 1;
    KTEST_EXPECT_FALSE(startup_valid(&r, r.size));
    r.endowments[1].slot = 3;
    r.endowments[1].text = r.endowments[0].text;
    KTEST_EXPECT_FALSE(startup_valid(&r, r.size));
    --r.endowment_count;
    KTEST_EXPECT_FALSE(startup_valid(&r, r.size));
    --r.handle_count;
    KTEST_EXPECT_TRUE(startup_valid(&r, r.size));
    r.text[r.arguments[0].text.offset + 1] = 0;
    KTEST_EXPECT_FALSE(startup_valid(&r, r.size));
}

KTEST_CASE(startup_rejects_excess_arguments_and_text) {
    startup s;
    startup_init(&s);
    char long_text[1537];
    __builtin_memset(long_text, 'a', sizeof(long_text));
    long_text[1536] = 0;
    KTEST_EXPECT_FALSE(startup_add_string(&s, long_text));
    KTEST_EXPECT_TRUE(startup_add_string(&s, long_text + 1));
    KTEST_EXPECT_FALSE(startup_add_string(&s, ""));
    KTEST_EXPECT_TRUE(startup_valid(&s.record, sizeof(s.record)));
    startup_init(&s);
    for (unsigned i = 0; i < STARTUP_ARGS; ++i) { KTEST_EXPECT_TRUE(startup_add_argument(&s, i)); }
    KTEST_EXPECT_FALSE(startup_add_string(&s, "another"));
    KTEST_EXPECT_FALSE(startup_add_argument(&s, 99));
    KTEST_EXPECT_TRUE(startup_valid(&s.record, s.record.size));
}
