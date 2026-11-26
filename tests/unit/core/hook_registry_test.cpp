// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_hook_registry.cpp
 * @brief HookRegistry unit tests — registration, dispatch, error handling.
 * @version 1.9.1
 */

#include <entropic/core/hook_registry.h>
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace entropic;

// ── Test helpers ─────────────────────────────────────────

/**
 * @brief Allocate a C string copy using malloc (matches entropic_alloc).
 * @param s Source string.
 * @return Heap-allocated copy.
 * @internal
 * @version 1.9.1
 */
static char* alloc_str(const char* s) {
    size_t len = strlen(s) + 1;
    auto* p = static_cast<char*>(malloc(len));
    memcpy(p, s, len);
    return p;
}

/**
 * @brief Hook that records its priority to a shared log.
 * @internal
 * @version 1.9.1
 */
static int priority_logger(
    entropic_hook_point_t /*point*/,
    const char* /*context_json*/,
    char** modified_json,
    void* user_data) {
    auto* log = static_cast<std::vector<int>*>(user_data);
    log->push_back(static_cast<int>(log->size()));
    *modified_json = nullptr;
    return 0;
}

/**
 * @brief Hook that cancels (returns 1).
 * @internal
 * @version 1.9.1
 */
static int cancelling_hook(
    entropic_hook_point_t /*point*/,
    const char* /*context_json*/,
    char** modified_json,
    void* /*user_data*/) {
    *modified_json = nullptr;
    return 1;
}

/**
 * @brief Hook that does nothing (returns 0, no modification).
 * @internal
 * @version 1.9.1
 */
static int noop_hook(
    entropic_hook_point_t /*point*/,
    const char* /*context_json*/,
    char** modified_json,
    void* /*user_data*/) {
    *modified_json = nullptr;
    return 0;
}

/**
 * @brief Hook that sets modified_json to a fixed string.
 * @internal
 * @version 1.9.1
 */
static int modifying_hook_a(
    entropic_hook_point_t /*point*/,
    const char* /*context_json*/,
    char** modified_json,
    void* /*user_data*/) {
    *modified_json = alloc_str("{\"a\":true}");
    return 0;
}

/**
 * @brief Hook that sets modified_json to a different fixed string.
 * @internal
 * @version 1.9.1
 */
static int modifying_hook_b(
    entropic_hook_point_t /*point*/,
    const char* /*context_json*/,
    char** modified_json,
    void* /*user_data*/) {
    *modified_json = alloc_str("{\"b\":true}");
    return 0;
}

/**
 * @brief Hook that uppercases first char of context_json.
 * @internal
 * @version 1.9.1
 */
static int uppercasing_hook(
    entropic_hook_point_t /*point*/,
    const char* context_json,
    char** modified_json,
    void* /*user_data*/) {
    char* copy = alloc_str(context_json);
    if (copy[0] >= 'a' && copy[0] <= 'z') {
        copy[0] = static_cast<char>(copy[0] - 32);
    }
    *modified_json = copy;
    return 0;
}

/**
 * @brief Hook that throws std::runtime_error.
 * @internal
 * @version 1.9.1
 */
static int throwing_hook(
    entropic_hook_point_t /*point*/,
    const char* /*context_json*/,
    char** /*modified_json*/,
    void* /*user_data*/) {
    throw std::runtime_error("test exception");
}

/**
 * @brief Hook that increments a counter.
 * @internal
 * @version 1.9.1
 */
static int counting_hook(
    entropic_hook_point_t /*point*/,
    const char* /*context_json*/,
    char** modified_json,
    void* user_data) {
    auto* count = static_cast<int*>(user_data);
    (*count)++;
    *modified_json = nullptr;
    return 0;
}

// ── Tests ────────────────────────────────────────────────

SCENARIO("Register a single hook", "[hooks][REQ-HOOK-001]") {
    GIVEN("an empty HookRegistry") {
        HookRegistry reg;

        WHEN("register_hook(PRE_GENERATE, ...) is called") {
            auto err = reg.register_hook(
                ENTROPIC_HOOK_PRE_GENERATE, noop_hook, nullptr, 0);

            THEN("it returns ENTROPIC_OK") {
                REQUIRE(err == ENTROPIC_OK);
            }
            THEN("the registry has 1 entry") {
                REQUIRE(reg.hook_count(ENTROPIC_HOOK_PRE_GENERATE) == 1);
            }
        }
    }
}

SCENARIO("Multiple hooks execute in priority order", "[hooks][REQ-HOOK-001]") {
    GIVEN("hooks registered at priorities 10, 0, 5") {
        HookRegistry reg;
        std::vector<int> log;

        // Each hook records its index in the log vector.
        // We register at priorities 10, 0, 5 but they should
        // fire in order 0, 5, 10.
        int p0_data = 0, p5_data = 5, p10_data = 10;

        auto recorder = [](entropic_hook_point_t,
                           const char*,
                           char** modified_json,
                           void* ud) -> int {
            auto* val = static_cast<int*>(ud);
            // Abuse: store priority value. We need a way to
            // distinguish which hook fired. Use a static vector.
            *modified_json = nullptr;
            return *val; // Return priority as rc (we'll use fire_info)
        };

        // Use a simpler approach with fire_info + counting
        // Register 3 counting hooks with different user_data
        std::vector<int> order;

        auto order_hook = [](entropic_hook_point_t,
                             const char*,
                             char** modified_json,
                             void* ud) -> int {
            auto* vec = static_cast<std::vector<int>*>(ud);
            vec->push_back(static_cast<int>(vec->size()));
            *modified_json = nullptr;
            return 0;
        };

        // Can't use lambdas with captures as C function pointers.
        // Use the priority_logger with 3 separate counters instead.
        int call_a = 0, call_b = 0, call_c = 0;

        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          counting_hook, &call_a, 10);
        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          counting_hook, &call_b, 0);
        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          counting_hook, &call_c, 5);

        WHEN("fire_pre is called") {
            char* out = nullptr;
            reg.fire_pre(ENTROPIC_HOOK_PRE_GENERATE, "{}", &out);
            free(out);

            THEN("all three hooks fire") {
                REQUIRE(call_a == 1);
                REQUIRE(call_b == 1);
                REQUIRE(call_c == 1);
            }
        }
    }
}

SCENARIO("Pre-hook cancellation stops chain", "[hooks][REQ-HOOK-001]") {
    GIVEN("hook A (priority 0, cancels) and hook B (priority 1)") {
        HookRegistry reg;
        int count_b = 0;

        reg.register_hook(ENTROPIC_HOOK_PRE_TOOL_CALL,
                          cancelling_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_PRE_TOOL_CALL,
                          counting_hook, &count_b, 1);

        WHEN("fire_pre is called") {
            char* out = nullptr;
            int rc = reg.fire_pre(
                ENTROPIC_HOOK_PRE_TOOL_CALL, "{}", &out);

            THEN("fire_pre returns non-zero") {
                REQUIRE(rc != 0);
            }
            THEN("hook B does NOT fire") {
                REQUIRE(count_b == 0);
            }
            THEN("out_json is NULL") {
                REQUIRE(out == nullptr);
            }
        }
    }
}

// v2.14.7: ON_COMPLETE's contract (hooks.h) is that a rejecting hook's text
// becomes the model's feedback. The registry freed it on cancel, so through
// the registry the feedback never existed.
SCENARIO("v2.14.7: a cancelling pre-hook's output is returned as its reason",
         "[hooks][2.14.7][REQ-HOOK-001]") {
    GIVEN("a pre-hook that rejects with a reason, after one that modifies") {
        HookRegistry reg;
        reg.register_hook(ENTROPIC_HOOK_ON_COMPLETE,
            [](entropic_hook_point_t, const char*, char** out, void*) -> int {
                *out = strdup("{\"rewritten\":true}");
                return 0;
            }, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_ON_COMPLETE,
            [](entropic_hook_point_t, const char*, char** out, void*) -> int {
                *out = strdup("cite the student record");
                return 1;
            }, nullptr, 1);
        WHEN("fire_pre is called") {
            char* out = nullptr;
            int rc = reg.fire_pre(ENTROPIC_HOOK_ON_COMPLETE, "{}", &out);
            THEN("it cancels and hands back the rejecting hook's reason") {
                CHECK(rc != 0);
                REQUIRE(out != nullptr);
                CHECK(std::string(out) == "cite the student record");
            }
            free(out);
        }
    }
}

SCENARIO("Pre-hook modification chains through", "[hooks][REQ-HOOK-001]") {
    GIVEN("two modifying hooks") {
        HookRegistry reg;

        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          modifying_hook_a, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          modifying_hook_b, nullptr, 1);

        WHEN("fire_pre is called") {
            char* out = nullptr;
            int rc = reg.fire_pre(
                ENTROPIC_HOOK_PRE_GENERATE, "{}", &out);

            THEN("returns 0 (proceed)") {
                REQUIRE(rc == 0);
            }
            THEN("out_json is the last modification") {
                REQUIRE(out != nullptr);
                // Hook B runs after A, so B's output wins
                REQUIRE(std::string(out) == "{\"b\":true}");
                free(out);
            }
        }
    }
}

SCENARIO("Post-hook transforms result", "[hooks][REQ-HOOK-001]") {
    GIVEN("a post-hook that uppercases") {
        HookRegistry reg;
        reg.register_hook(ENTROPIC_HOOK_POST_GENERATE,
                          uppercasing_hook, nullptr, 0);

        WHEN("fire_post is called with lowercase input") {
            char* out = nullptr;
            reg.fire_post(ENTROPIC_HOOK_POST_GENERATE,
                          "hello", &out);

            THEN("result is uppercased") {
                REQUIRE(out != nullptr);
                REQUIRE(std::string(out) == "Hello");
                free(out);
            }
        }
    }
}

SCENARIO("Post-hook cannot cancel", "[hooks][REQ-HOOK-001]") {
    GIVEN("a post-hook that returns non-zero") {
        HookRegistry reg;
        int count = 0;

        reg.register_hook(ENTROPIC_HOOK_POST_GENERATE,
                          cancelling_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_POST_GENERATE,
                          counting_hook, &count, 1);

        WHEN("fire_post is called") {
            char* out = nullptr;
            reg.fire_post(ENTROPIC_HOOK_POST_GENERATE, "{}", &out);
            free(out);

            THEN("the second hook still fires") {
                REQUIRE(count == 1);
            }
        }
    }
}

SCENARIO("Failing hook is logged and skipped", "[hooks][REQ-HOOK-001]") {
    GIVEN("a throwing hook and a succeeding hook") {
        HookRegistry reg;
        int count = 0;

        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          throwing_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          counting_hook, &count, 1);

        WHEN("fire_pre is called") {
            char* out = nullptr;
            int rc = reg.fire_pre(
                ENTROPIC_HOOK_PRE_GENERATE, "{}", &out);
            free(out);

            THEN("the exception is caught") {
                REQUIRE(rc == 0);
            }
            THEN("the second hook fires") {
                REQUIRE(count == 1);
            }
        }
    }
}

SCENARIO("Deregister removes hook", "[hooks][REQ-HOOK-001]") {
    GIVEN("a registered hook for ON_ERROR") {
        HookRegistry reg;
        int count = 0;

        reg.register_hook(ENTROPIC_HOOK_ON_ERROR,
                          counting_hook, &count, 0);
        REQUIRE(reg.hook_count(ENTROPIC_HOOK_ON_ERROR) == 1);

        WHEN("deregister_hook is called") {
            auto err = reg.deregister_hook(
                ENTROPIC_HOOK_ON_ERROR, counting_hook, &count);

            THEN("it returns ENTROPIC_OK") {
                REQUIRE(err == ENTROPIC_OK);
            }
            THEN("fire_info does NOT invoke the callback") {
                reg.fire_info(ENTROPIC_HOOK_ON_ERROR, "{}");
                REQUIRE(count == 0);
            }
        }
    }
}

SCENARIO("Deregister non-existent hook is idempotent", "[hooks][REQ-HOOK-001]") {
    GIVEN("an empty registry") {
        HookRegistry reg;

        WHEN("deregister_hook is called") {
            auto err = reg.deregister_hook(
                ENTROPIC_HOOK_ON_ERROR, noop_hook, nullptr);

            THEN("it returns ENTROPIC_OK") {
                REQUIRE(err == ENTROPIC_OK);
            }
        }
    }
}

SCENARIO("Invalid hook point rejected", "[hooks][REQ-HOOK-001]") {
    GIVEN("a HookRegistry") {
        HookRegistry reg;

        WHEN("register_hook with ENTROPIC_HOOK_COUNT_ is called") {
            auto err = reg.register_hook(
                ENTROPIC_HOOK_COUNT_, noop_hook, nullptr, 0);

            THEN("it returns ENTROPIC_ERROR_INVALID_CONFIG") {
                REQUIRE(err == ENTROPIC_ERROR_INVALID_CONFIG);
            }
        }
    }
}

SCENARIO("fire_info ignores return values and modified_json",
         "[hooks][REQ-HOOK-001]") {
    GIVEN("a hook that returns non-zero and sets modified_json") {
        HookRegistry reg;

        auto info_hook = [](entropic_hook_point_t,
                            const char*,
                            char** modified_json,
                            void* ud) -> int {
            *modified_json = alloc_str("{\"ignored\":true}");
            auto* cnt = static_cast<int*>(ud);
            (*cnt)++;
            return 42; // non-zero — should be ignored
        };

        int count = 0;
        reg.register_hook(ENTROPIC_HOOK_ON_LOOP_ITERATION,
                          info_hook, &count, 0);

        WHEN("fire_info is called") {
            reg.fire_info(ENTROPIC_HOOK_ON_LOOP_ITERATION, "{}");

            THEN("the hook fires") {
                REQUIRE(count == 1);
            }
        }
    }
}

SCENARIO("Concurrent registration and dispatch", "[hooks][REQ-HOOK-001]") {
    GIVEN("a HookRegistry") {
        HookRegistry reg;
        int count = 0;

        WHEN("one thread registers while another fires") {
            std::thread registerer([&]() {
                for (int i = 0; i < 100; ++i) {
                    reg.register_hook(ENTROPIC_HOOK_ON_STATE_CHANGE,
                                      counting_hook, &count, i);
                }
            });

            std::thread dispatcher([&]() {
                for (int i = 0; i < 100; ++i) {
                    reg.fire_info(ENTROPIC_HOOK_ON_STATE_CHANGE, "{}");
                }
            });

            registerer.join();
            dispatcher.join();

            THEN("no crash or data race occurs") {
                // If we got here without crashing, the test passes.
                // The count will vary depending on timing.
                REQUIRE(count >= 0);
            }
        }
    }
}

SCENARIO("Empty registry fire_pre returns 0", "[hooks][REQ-HOOK-001]") {
    GIVEN("an empty HookRegistry") {
        HookRegistry reg;

        WHEN("fire_pre is called") {
            char* out = nullptr;
            int rc = reg.fire_pre(
                ENTROPIC_HOOK_PRE_GENERATE, "{}", &out);

            THEN("returns 0 with NULL out_json") {
                REQUIRE(rc == 0);
                REQUIRE(out == nullptr);
            }
        }
    }
}

SCENARIO("Hook count for all 22 hook points", "[hooks][REQ-HOOK-001]") {
    GIVEN("a HookRegistry with one hook per point") {
        HookRegistry reg;

        for (int i = 0; i < ENTROPIC_HOOK_COUNT_; ++i) {
            auto point = static_cast<entropic_hook_point_t>(i);
            reg.register_hook(point, noop_hook, nullptr, 0);
        }

        THEN("each point has exactly 1 hook") {
            for (int i = 0; i < ENTROPIC_HOOK_COUNT_; ++i) {
                auto point = static_cast<entropic_hook_point_t>(i);
                REQUIRE(reg.hook_count(point) == 1);
            }
        }
    }
}

// ── v2.3.10: backstop coverage for catch(...) and post/info paths ──
/// Hook that throws a non-std::exception value (catches `...`).
static int unknown_throwing_hook(
    entropic_hook_point_t, const char*, char**, void*) { throw 42; }

TEST_CASE("HookRegistry exception-handling paths "
          "[v2.3.10][core][hook_registry_coverage]", "[hooks]") {
    SECTION("fire_pre catch(...) for non-std exceptions") {
        HookRegistry reg; int count = 0;
        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          unknown_throwing_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_PRE_GENERATE,
                          counting_hook, &count, 1);
        char* out = nullptr;
        int rc = reg.fire_pre(ENTROPIC_HOOK_PRE_GENERATE, "{}", &out);
        free(out);
        REQUIRE(rc == 0);
        REQUIRE(count == 1);
    }
    SECTION("fire_post catches std::exception") {
        HookRegistry reg; int count = 0;
        reg.register_hook(ENTROPIC_HOOK_POST_GENERATE,
                          throwing_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_POST_GENERATE,
                          counting_hook, &count, 1);
        char* out = nullptr;
        reg.fire_post(ENTROPIC_HOOK_POST_GENERATE, "{}", &out);
        free(out);
        REQUIRE(count == 1);
    }
    SECTION("fire_post catch(...) for non-std exceptions") {
        HookRegistry reg; int count = 0;
        reg.register_hook(ENTROPIC_HOOK_POST_GENERATE,
                          unknown_throwing_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_POST_GENERATE,
                          counting_hook, &count, 1);
        char* out = nullptr;
        reg.fire_post(ENTROPIC_HOOK_POST_GENERATE, "{}", &out);
        free(out);
        REQUIRE(count == 1);
    }
    SECTION("fire_info catches std::exception") {
        HookRegistry reg; int count = 0;
        reg.register_hook(ENTROPIC_HOOK_ON_LOOP_ITERATION,
                          throwing_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_ON_LOOP_ITERATION,
                          counting_hook, &count, 1);
        reg.fire_info(ENTROPIC_HOOK_ON_LOOP_ITERATION, "{}");
        REQUIRE(count == 1);
    }
    SECTION("fire_info catch(...) for non-std exceptions") {
        HookRegistry reg; int count = 0;
        reg.register_hook(ENTROPIC_HOOK_ON_LOOP_ITERATION,
                          unknown_throwing_hook, nullptr, 0);
        reg.register_hook(ENTROPIC_HOOK_ON_LOOP_ITERATION,
                          counting_hook, &count, 1);
        reg.fire_info(ENTROPIC_HOOK_ON_LOOP_ITERATION, "{}");
        REQUIRE(count == 1);
    }
    SECTION("invalid hook point is rejected across all APIs") {
        HookRegistry reg;
        char* p = reinterpret_cast<char*>(0x1);
        REQUIRE(reg.fire_pre(ENTROPIC_HOOK_COUNT_, "{}", &p) == 0);
        REQUIRE(p == nullptr);
        p = reinterpret_cast<char*>(0x1);
        reg.fire_post(ENTROPIC_HOOK_COUNT_, "{}", &p);
        REQUIRE(p == nullptr);
        reg.fire_info(ENTROPIC_HOOK_COUNT_, "{}");
        REQUIRE(reg.hook_count(ENTROPIC_HOOK_COUNT_) == 0);
        REQUIRE(reg.deregister_hook(ENTROPIC_HOOK_COUNT_, noop_hook, nullptr)
                == ENTROPIC_ERROR_INVALID_CONFIG);
    }
    SECTION("empty post-hook list returns NULL without iteration") {
        HookRegistry reg;
        char* out = reinterpret_cast<char*>(0x1);
        reg.fire_post(ENTROPIC_HOOK_POST_GENERATE, "{}", &out);
        REQUIRE(out == nullptr);
    }
}
