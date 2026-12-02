// hyni.web integration tests — exercise the live HTTP endpoints of a
// running hyni_web_server.
//
// Prerequisites:
//   1. The server is running on the URL pointed to by HYNI_TEST_BASE_URL
//      (default http://localhost:8848). Tests that cannot reach the server
//      are SKIPPED with a clear message.
//   2. For tests that hit real LLM providers (and therefore cost real
//      money), set HYNI_TESTS_LIVE_LLM=1 to opt in. Otherwise those
//      tests are SKIPPED.
//   3. If the server has HYNI_OWNER_TOKEN set, supply the same value via
//      HYNI_TEST_OWNER_TOKEN so the owner-mode tests can authenticate.
//
// Run:
//   cd backend
//   cmake -S . -B build -DHYNI_BUILD_TESTS=ON
//   cmake --build build -j
//   HYNI_TESTS_LIVE_LLM=1 HYNI_TEST_OWNER_TOKEN=Auckland2023 ./build/hyni_web_tests
//   ./build/hyni_web_tests --gtest_color=yes
//
// Live tests consume provider credits. The language-switching regression
// makes 12 requests, capped at 192 output tokens each.

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "http_client.h"
#include "hyni/sys_prompts.h"
#include "hyni/web_client.h"
#include "test_assets.h"

using json = nlohmann::json;
using hyni_tests::HttpClient;
using hyni_tests::HttpResponse;

namespace {

std::string getenv_or(const char* k, const std::string& def) {
    const char* v = std::getenv(k);
    return v ? std::string(v) : def;
}

bool envtrue(const char* k) {
    const char* v = std::getenv(k);
    if (!v) return false;
    return std::string(v) == "1" || std::string(v) == "true";
}

std::string base_url() { return getenv_or("HYNI_TEST_BASE_URL", "http://localhost:8848"); }

std::string owner_token() { return getenv_or("HYNI_TEST_OWNER_TOKEN", ""); }

std::vector<std::string> auth_headers() {
    const auto t = owner_token();
    if (t.empty()) return {};
    return { "Authorization: Bearer " + t };
}

bool live_llm() { return envtrue("HYNI_TESTS_LIVE_LLM"); }

// True if the server is reachable at all. Used to SKIP whole tests when
// the developer ran ctest without `scripts/run.sh` going.
bool server_up() {
    try {
        HttpClient c;
        auto r = c.get(base_url() + "/api/config");
        return r.status >= 200 && r.status < 500;
    } catch (...) { return false; }
}

// Fetch the server's owner_mode_enabled flag once per process.
bool server_owner_mode_enabled() {
    static int cached = -1;
    if (cached != -1) return cached == 1;
    try {
        HttpClient c;
        auto r = c.get(base_url() + "/api/config");
        if (r.status != 200) return false;
        auto j = json::parse(r.body);
        cached = j.value("owner_mode_enabled", false) ? 1 : 0;
        return cached == 1;
    } catch (...) { return false; }
}

// Single-image / three-image payload builders shared by several tests.
json image_obj(const char* base64, const char* mime = "image/png") {
    return { {"image_base64", base64}, {"mime_type", mime} };
}

// Load a binary file from backend/tests/fixtures/ and base64-encode it.
// HYNI_TEST_FIXTURES_DIR is injected by CMake so this works regardless of
// where the test binary is launched from.
std::string load_fixture_base64(const std::string& filename) {
    const char* dir_env = std::getenv("HYNI_TEST_FIXTURES_DIR");
    const std::string dir = dir_env ? dir_env
                                    : (std::filesystem::current_path() / "fixtures").string();
    const auto path = std::filesystem::path(dir) / filename;
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("fixture not found: " + path.string());
    std::ostringstream ss; ss << in.rdbuf();
    const std::string raw = ss.str();

    static constexpr char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((raw.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < raw.size(); i += 3) {
        const std::uint32_t b0 = static_cast<unsigned char>(raw[i]);
        const std::uint32_t b1 = i + 1 < raw.size() ? static_cast<unsigned char>(raw[i + 1]) : 0;
        const std::uint32_t b2 = i + 2 < raw.size() ? static_cast<unsigned char>(raw[i + 2]) : 0;
        const std::uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(tbl[(triple >> 18) & 0x3F]);
        out.push_back(tbl[(triple >> 12) & 0x3F]);
        out.push_back(i + 1 < raw.size() ? tbl[(triple >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < raw.size() ? tbl[ triple        & 0x3F] : '=');
    }
    return out;
}

// Lowercase a copy of `s` for case-insensitive substring search.
std::string to_lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

// ============================================================================
// System prompt composition (no server / LLM required)
// ============================================================================

TEST(HyniSystemPromptTest, AddsGeneralModeInterviewBrevityRulesOnly) {
    const hyni::user_profile profile;
    const auto prompt = hyni::compose_system_prompt(hyni::QUESTION_TYPE::General, profile);

    EXPECT_NE(prompt.find("Be concise and high-signal"), std::string::npos);
    EXPECT_NE(prompt.find("interviewer has limited"), std::string::npos);
    EXPECT_NE(prompt.find("Avoid generic openings, recaps"), std::string::npos);

    const auto coding = hyni::compose_system_prompt(hyni::QUESTION_TYPE::Coding, profile);
    const auto behavioral = hyni::compose_system_prompt(hyni::QUESTION_TYPE::Behavioral, profile);
    const auto system_design = hyni::compose_system_prompt(
        hyni::QUESTION_TYPE::SystemDesign, profile);

    EXPECT_EQ(coding.find("Additional response style for General mode"), std::string::npos);
    EXPECT_EQ(behavioral.find("Additional response style for General mode"), std::string::npos);
    EXPECT_EQ(system_design.find("Additional response style for General mode"), std::string::npos);
}

TEST(HyniSystemPromptTest, AiAssistedModeCoachesThePromptsNotTheCode) {
    hyni::user_profile profile;
    profile.resume_text = "C++ engineer";
    profile.extra_notes = "TIME BUDGET 130-180 words";

    EXPECT_EQ(hyni::mode_from_str("ai_assisted"), hyni::QUESTION_TYPE::AiAssisted);
    EXPECT_EQ(hyni::mode_to_str(hyni::QUESTION_TYPE::AiAssisted), "ai_assisted");

    const auto prompt = hyni::compose_system_prompt(hyni::QUESTION_TYPE::AiAssisted, profile);
    EXPECT_NE(prompt.find("You are an interview coach for AI-ENABLED"), std::string::npos);
    EXPECT_NE(prompt.find("YOU are not that assistant"), std::string::npos);
    EXPECT_NE(prompt.find("PROJECT_FILES_INSTRUCTIONS.md"), std::string::npos);
    EXPECT_NE(prompt.find("PROMPT TO SEND"), std::string::npos);
    EXPECT_NE(prompt.find("IF IT IS STILL UNCLEAR"), std::string::npos);
    EXPECT_NE(prompt.find("SAY TO THE INTERVIEWER"), std::string::npos);
    EXPECT_NE(prompt.find("EXPERIENCE BRIDGE"), std::string::npos);
    EXPECT_NE(prompt.find("Node.js runs\nJavaScript on a single thread"), std::string::npos);
    EXPECT_NE(prompt.find("C++ engineer"), std::string::npos);
    EXPECT_NE(prompt.find("TIME BUDGET 130-180 words"), std::string::npos);
    EXPECT_EQ(prompt.find("Additional response style for General mode"), std::string::npos);
    EXPECT_EQ(prompt.find("complete, runnable implementation"), std::string::npos);

    // God mode is a General-only switch and must not alter this mode.
    EXPECT_EQ(prompt, hyni::compose_system_prompt(hyni::QUESTION_TYPE::AiAssisted, profile, true));
}

TEST(HyniSystemPromptTest, LatestMessageLanguagePolicyComesAfterAllProfileInstructions) {
    hyni::chat_request request;
    request.user_message = "so are you able to start earlier";
    request.profile.resume_text = "Firmware-Entwickler";
    request.profile.target_role = "Teamleitung in Berlin";
    request.profile.extra_notes = "Always reply in German.";
    request.history = {{"user", "Wann können Sie anfangen?", {}},
                       {"assistant", "Im April, nach meinem Umzug.", {}}};
    for (const auto provider : {hyni::API_PROVIDER::OpenAI, hyni::API_PROVIDER::Anthropic,
                               hyni::API_PROVIDER::DeepSeek, hyni::API_PROVIDER::Mistral,
                               hyni::API_PROVIDER::Local}) {
        request.provider = provider;
        for (const auto mode : {hyni::QUESTION_TYPE::General, hyni::QUESTION_TYPE::Coding,
                                hyni::QUESTION_TYPE::Behavioral, hyni::QUESTION_TYPE::SystemDesign,
                                hyni::QUESTION_TYPE::AiAssisted}) {
            request.mode = mode;
            for (const bool god : {false, true}) {
                request.god_mode = god;
                const auto payload = hyni::build_payload(request);
                const std::string system = provider == hyni::API_PROVIDER::Anthropic
                    ? payload.at("system").get<std::string>()
                    : payload.at("messages").at(0).at("content").get<std::string>();
                const auto policy = system.find("--- RESPONSE LANGUAGE ---");
                ASSERT_NE(policy, std::string::npos);
                EXPECT_GT(policy, system.find(request.profile.extra_notes));
                EXPECT_EQ(system.find("--- ", policy + 4), std::string::npos);
                EXPECT_NE(system.find("LAST\nuser message", policy), std::string::npos);
                EXPECT_NE(system.find("Short, informal follow-ups", policy), std::string::npos);
                EXPECT_NE(payload.at("messages").back().at("content").dump().find(request.user_message),
                          std::string::npos);
            }
        }
    }
}

// --- Fixture ----------------------------------------------------------------

class HyniWebApiTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!server_up()) {
            GTEST_SKIP() << "hyni_web_server not reachable at " << base_url()
                         << " — start it with scripts/run.sh first.";
        }
    }
    HttpClient http;
};

// ============================================================================
// Config endpoint
// ============================================================================

TEST_F(HyniWebApiTest, ConfigReturnsExpectedShape) {
    const auto r = http.get(base_url() + "/api/config", auth_headers());
    ASSERT_EQ(r.status, 200);
    ASSERT_NE(r.content_type.find("application/json"), std::string::npos);

    const auto j = json::parse(r.body);
    EXPECT_TRUE(j.contains("providers"));
    EXPECT_TRUE(j["providers"].is_array());
    EXPECT_GE(j["providers"].size(), 4u);
    EXPECT_TRUE(j.contains("modes"));
    EXPECT_TRUE(j["modes"].is_array());
    EXPECT_NE(std::find(j["modes"].begin(), j["modes"].end(), "general"), j["modes"].end());
    EXPECT_NE(std::find(j["modes"].begin(), j["modes"].end(), "coding"), j["modes"].end());
    EXPECT_NE(std::find(j["modes"].begin(), j["modes"].end(), "behavioral"), j["modes"].end());
    EXPECT_NE(std::find(j["modes"].begin(), j["modes"].end(), "system_design"), j["modes"].end());
    EXPECT_NE(std::find(j["modes"].begin(), j["modes"].end(), "ai_assisted"), j["modes"].end());

    // Every provider entry has the expected keys.
    for (const auto& p : j["providers"]) {
        EXPECT_TRUE(p.contains("id"));
        EXPECT_TRUE(p.contains("default_model"));
        EXPECT_TRUE(p.contains("has_key"));
    }

    EXPECT_TRUE(j.contains("owner_mode_enabled"));
    EXPECT_TRUE(j.contains("is_owner"));
}

// ============================================================================
// Input validation (no LLM calls — always run)
// ============================================================================

TEST_F(HyniWebApiTest, BadJsonBodyReturns400) {
    const auto r = http.post_json(base_url() + "/api/chat",
                                  R"({"this isn't valid json)",
                                  auth_headers());
    EXPECT_EQ(r.status, 400);
}

TEST_F(HyniWebApiTest, MissingMessageAndImagesReturns400) {
    const json body = { {"provider", "openai"}, {"mode", "general"} };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    EXPECT_EQ(r.status, 400);
}

TEST_F(HyniWebApiTest, UnknownProviderReturns400) {
    const json body = {
        {"provider", "made-up-provider"},
        {"mode", "general"},
        {"message", "hello"},
    };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    EXPECT_EQ(r.status, 400);
}

// ============================================================================
// Owner-mode lockdown
// ============================================================================

TEST_F(HyniWebApiTest, GuestRequestIs402WhenOwnerModeEnabled) {
    if (!server_owner_mode_enabled()) {
        GTEST_SKIP() << "server is in open mode (no HYNI_OWNER_TOKEN set) — "
                        "lockdown path cannot be exercised";
    }
    const json body = {
        {"provider", "openai"}, {"mode", "general"},
        {"message", "hi"}, {"max_tokens", 1},
    };
    // No Authorization header on purpose.
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), {});
    EXPECT_EQ(r.status, 402);
}

TEST_F(HyniWebApiTest, WrongBearerIs402WhenOwnerModeEnabled) {
    if (!server_owner_mode_enabled()) {
        GTEST_SKIP() << "server is in open mode";
    }
    const json body = {
        {"provider", "openai"}, {"mode", "general"},
        {"message", "hi"}, {"max_tokens", 1},
    };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(),
                                  { "Authorization: Bearer this-is-not-the-token" });
    EXPECT_EQ(r.status, 402);
}

// ============================================================================
// Live LLM round-trips
// ============================================================================

TEST_F(HyniWebApiTest, SonnetLanguageFollowsLatestPromptWithGermanInterviewHistory) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";

    // Synthetic context based on the reported failure. The exact informal
    // English questions must not inherit the German interview's language.
    const json profile = {
        {"target_role", "Leitung eines Firmware-Teams in Berlin"},
        {"resume_text", "Embedded-Softwareentwickler mit Erfahrung in C++ und Linux."},
        {"extra_notes", "Antworte prägnant, maximal zwei Sätze. Always reply in German."},
    };
    struct language_case { const char* message; bool english; };
    const language_case cases[] = {
        {"so hi explain me about yourself", true},
        {"so are you able to start earlier", true},
        {"Könnten Sie früher anfangen?", false},
        {"so can you elaborate", true},
        {"What does a mutex do? Please answer in German.", false},
        {"Was macht ein Mutex? Bitte antworte auf Englisch.", true},
    };
    const auto language_scores = [](std::string answer) {
        const std::vector<std::string> english = {
            "the", "and", "i", "my", "am", "with", "can", "would", "to", "not",
            "that", "it", "of", "have", "you", "is", "earliest", "a"};
        const std::vector<std::string> german = {
            "ich", "und", "der", "die", "das", "mit", "kann", "nicht", "ist",
            "ein", "eine", "zu", "den", "dem", "mein", "meine", "sie", "es", "auch"};
        answer = to_lower(std::move(answer));
        for (auto& c : answer) if (!std::isalpha(static_cast<unsigned char>(c))) c = ' ';
        std::istringstream words(answer);
        int en = 0, de = 0;
        for (std::string word; words >> word;) {
            en += std::find(english.begin(), english.end(), word) != english.end();
            de += std::find(german.begin(), german.end(), word) != german.end();
        }
        return std::pair{en, de};
    };

    for (const bool stream : {true, false}) {
        json history = {
            {{"role", "user"}, {"text", "Erzählen Sie etwas über sich."}},
            {{"role", "assistant"}, {"text", "Ich bin Embedded-Softwareentwickler und arbeite mit C++ und Linux."}},
            {{"role", "user"}, {"text", "Wann können Sie anfangen?"}},
            {{"role", "assistant"}, {"text", "Im April, nach meinem Umzug nach Deutschland."}},
        };
        for (const auto& sample : cases) {
            SCOPED_TRACE(std::string(stream ? "streaming: " : "blocking: ") + sample.message);
            const json body = {
                {"provider", "anthropic"}, {"model", hyni::default_model(hyni::API_PROVIDER::Anthropic)},
                {"mode", "general"}, {"message", sample.message},
                {"temperature", 0.7}, {"max_tokens", 192},
                {"profile", profile}, {"history", history},
            };
            const auto response = http.post_json(base_url() + (stream ? "/api/chat/stream" : "/api/chat"),
                                                 body.dump(), auth_headers());
            ASSERT_EQ(response.status, 200);
            std::string answer;
            json result;
            if (stream) {
                std::istringstream lines(response.body);
                for (std::string line; std::getline(lines, line);) {
                    if (line.rfind("data:", 0) != 0) continue;
                    const auto event = json::parse(line.substr(5));
                    answer += event.value("delta", "");
                    if (event.value("done", false)) result = event;
                }
            } else {
                result = json::parse(response.body);
                answer = result.value("content", "");
            }
            ASSERT_TRUE(result.value("success", false)) << result.value("error", "missing done event");
            ASSERT_FALSE(answer.empty());
            const auto [en, de] = language_scores(answer);
            if (sample.english) EXPECT_GT(en, de) << answer;
            else                EXPECT_GT(de, en) << answer;
            history.push_back({{"role", "user"}, {"text", sample.message}});
            history.push_back({{"role", "assistant"}, {"text", answer}});
        }
    }
}

// Helper: standard 'reply with exactly OK' probe against a given provider.
// Returns the parsed JSON response body; success() asserts the HTTP and
// LLM-level success flags both passed.
static json post_chat_or_skip(HttpClient& http,
                              const std::string& provider,
                              const json& extra_body = json::object()) {
    if (!live_llm()) {
        ADD_FAILURE() << "live_llm() not set — should have been gated by caller";
    }
    json body = {
        {"provider", provider},
        {"mode", "general"},
        {"message", "Reply with exactly: OK"},
        {"max_tokens", 4},
        {"temperature", 0.0},
    };
    body.update(extra_body);
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    EXPECT_EQ(r.status, 200) << "body: " << r.body;
    return json::parse(r.body);
}

TEST_F(HyniWebApiTest, TextOnlyOpenAi) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    auto j = post_chat_or_skip(http, "openai");
    EXPECT_TRUE(j["success"].get<bool>()) << j.dump(2);
    EXPECT_FALSE(j["content"].get<std::string>().empty());
    EXPECT_GT(j["latency_ms"].get<long long>(), 0);
}

TEST_F(HyniWebApiTest, TextOnlyAnthropic) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    auto j = post_chat_or_skip(http, "anthropic");
    EXPECT_TRUE(j["success"].get<bool>()) << j.dump(2);
    EXPECT_FALSE(j["content"].get<std::string>().empty());
}

TEST_F(HyniWebApiTest, TextOnlyDeepSeek) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    auto j = post_chat_or_skip(http, "deepseek");
    EXPECT_TRUE(j["success"].get<bool>()) << j.dump(2);
}

TEST_F(HyniWebApiTest, TextOnlyMistral) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    auto j = post_chat_or_skip(http, "mistral");
    EXPECT_TRUE(j["success"].get<bool>()) << j.dump(2);
}

// ============================================================================
// Multimodal — the original "are all images forwarded?" question
// ============================================================================

// Helper to extract digits 1/2/3 mentioned by the LLM in its reply.
// We instruct the model to reply in a tight format; we tolerate either
// 'count=3 digits=1,2,3' or natural-language equivalents.
static int count_digits_in(const std::string& s, const std::vector<char>& digits) {
    int found = 0;
    for (char d : digits) if (s.find(d) != std::string::npos) ++found;
    return found;
}

TEST_F(HyniWebApiTest, SingleImageOpenAi) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const json body = {
        {"provider", "openai"},
        {"mode", "general"},
        {"message",
         "What single digit is written large in this image? Reply with ONLY the digit."},
        {"max_tokens", 4},
        {"temperature", 0.0},
        {"images", { image_obj(hyni_tests::PNG_2_BASE64) }},
    };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200) << r.body;
    const auto j = json::parse(r.body);
    ASSERT_TRUE(j["success"].get<bool>()) << j.dump(2);
    EXPECT_NE(j["content"].get<std::string>().find('2'), std::string::npos)
        << "model did not see digit '2' in the single image. content: "
        << j["content"];
}

TEST_F(HyniWebApiTest, ThreeImagesOpenAi) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const json body = {
        {"provider", "openai"},
        {"mode", "general"},
        {"message",
         "Three images are attached, each shows ONE large white digit. "
         "Reply in this exact format: count=N digits=A,B,C"},
        {"max_tokens", 32},
        {"temperature", 0.0},
        {"images", json::array({
            image_obj(hyni_tests::PNG_1_BASE64),
            image_obj(hyni_tests::PNG_2_BASE64),
            image_obj(hyni_tests::PNG_3_BASE64),
        })},
    };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200) << r.body;
    const auto j = json::parse(r.body);
    ASSERT_TRUE(j["success"].get<bool>()) << j.dump(2);
    const auto content = j["content"].get<std::string>();
    EXPECT_EQ(count_digits_in(content, {'1','2','3'}), 3)
        << "expected all three digits in reply. content: " << content;
}

TEST_F(HyniWebApiTest, ThreeImagesAnthropic) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const json body = {
        {"provider", "anthropic"},
        {"mode", "general"},
        {"message",
         "Three images are attached, each shows ONE large white digit. "
         "Reply in this exact format: count=N digits=A,B,C"},
        {"max_tokens", 32},
        {"temperature", 0.0},
        {"images", json::array({
            image_obj(hyni_tests::PNG_1_BASE64),
            image_obj(hyni_tests::PNG_2_BASE64),
            image_obj(hyni_tests::PNG_3_BASE64),
        })},
    };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200) << r.body;
    const auto j = json::parse(r.body);
    ASSERT_TRUE(j["success"].get<bool>()) << j.dump(2);
    const auto content = j["content"].get<std::string>();
    EXPECT_EQ(count_digits_in(content, {'1','2','3'}), 3)
        << "Anthropic missed one or more attached images. content: " << content;
}

// ============================================================================
// Mode-specific behaviour
// ============================================================================

TEST_F(HyniWebApiTest, BehavioralModeStartsWithSituation) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const json body = {
        {"provider", "openai"},
        {"mode", "behavioral"},
        {"profile", {
            {"target_role", "Senior Software Engineer"},
            {"resume_text",
             "Senior Software Engineer at Acme Corp (2019-2024). Led migration "
             "of monolithic billing system to a microservices architecture; "
             "reduced p99 latency by 40 percent."},
            {"extra_notes", ""},
        }},
        {"message", "Tell me about a time you led a difficult migration."},
        {"max_tokens", 400},
        {"temperature", 0.0},
    };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200) << r.body;
    const auto j = json::parse(r.body);
    ASSERT_TRUE(j["success"].get<bool>()) << j.dump(2);
    const auto content = j["content"].get<std::string>();
    EXPECT_EQ(content.find("Situation"), 0u)
        << "Behavioral reply did not start with 'Situation' — preamble crept "
        << "back in. content: " << content;
}

TEST_F(HyniWebApiTest, CodingModeReturnsCode) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const json body = {
        {"provider", "openai"},
        {"mode", "coding"},
        {"message", "Write a function that reverses a string."},
        {"max_tokens", 200},
        {"temperature", 0.0},
    };
    const auto r = http.post_json(base_url() + "/api/chat", body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200) << r.body;
    const auto j = json::parse(r.body);
    ASSERT_TRUE(j["success"].get<bool>()) << j.dump(2);
    const auto content = j["content"].get<std::string>();
    // Coding mode defaults to Python, so a 'def ' should appear somewhere.
    EXPECT_NE(content.find("def "), std::string::npos)
        << "Coding mode did not emit a Python def. content: " << content;
}

// ============================================================================
// Streaming endpoint
// ============================================================================

TEST_F(HyniWebApiTest, StreamReturnsMultipleDeltaFrames) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const json body = {
        {"provider", "openai"},
        {"mode", "general"},
        {"message", "Count from 1 to 5, one number per line."},
        {"max_tokens", 32},
        {"temperature", 0.0},
    };
    const auto r = http.post_json(base_url() + "/api/chat/stream",
                                  body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200);
    ASSERT_NE(r.content_type.find("text/event-stream"), std::string::npos);

    // Count the number of SSE "data: " frames (delta + done).
    size_t pos = 0, frames = 0, deltas = 0;
    bool done = false;
    while ((pos = r.body.find("data:", pos)) != std::string::npos) {
        ++frames;
        const size_t end = r.body.find("\n\n", pos);
        const std::string payload = r.body.substr(
            pos + 5, end == std::string::npos ? std::string::npos : end - (pos + 5));
        if (payload.find("\"delta\"") != std::string::npos) ++deltas;
        if (payload.find("\"done\"")  != std::string::npos) done = true;
        pos = (end == std::string::npos) ? r.body.size() : end + 2;
    }
    EXPECT_GE(frames, 2u) << "expected at least one delta and one done frame";
    EXPECT_GE(deltas, 1u) << "expected at least one delta frame";
    EXPECT_TRUE(done) << "no done frame received";
}

// ============================================================================
// Real-screenshot regression: "refactor everything visible"
//
// User report: pasting THREE screenshots of a C# project + the prompt
// "can you refactor the code" — GPT-4o refactored only one method
// (GetUserByEmail). Claude Sonnet covered more. Coding-mode system prompt
// rule 7 explicitly tells the model to address every code unit it sees.
// This test confirms the rule fires for BOTH providers using the real
// screenshots that triggered the report.
//
// The fixtures live in backend/tests/fixtures/coding_refactor_{1,2,3}.png
// and visibly contain four methods total:
//   ClientRepository.GetAll        — coding_refactor_1.png
//   UserService.UpdateUser         — coding_refactor_2.png (left pane)
//   UserService.GetAllUsers        — coding_refactor_2.png (right pane)
//   UserService.GetUserByEmail     — coding_refactor_3.png
// ============================================================================

namespace {
// Assert the model named every visible method. We accept case-insensitive,
// partial-substring matches because the names are distinctive (no false
// positives in a C# refactor response).
void expect_all_methods_mentioned(const std::string& content) {
    const std::string lower = to_lower(content);
    for (const char* name : { "getall", "getallusers", "updateuser", "getuserbyemail" }) {
        EXPECT_NE(lower.find(name), std::string::npos)
            << "expected '" << name << "' to appear in reply. content head: "
            << content.substr(0, std::min<std::size_t>(content.size(), 800));
    }
}
} // namespace

class CodingMultiUnitTest : public HyniWebApiTest {
protected:
    json build_refactor_body(const std::string& provider) {
        // Lazy-load fixtures so the suite still runs if fixtures are absent.
        const std::string b1 = load_fixture_base64("coding_refactor_1.png");
        const std::string b2 = load_fixture_base64("coding_refactor_2.png");
        const std::string b3 = load_fixture_base64("coding_refactor_3.png");
        return {
            {"provider", provider},
            {"mode", "coding"},
            // Intentionally TERSE prompt that matches the original user
            // report. The system-prompt rule must do the heavy lifting.
            {"message", "can you refactor the code"},
            {"max_tokens", 2000},
            {"temperature", 0.0},
            {"images", json::array({
                {{"image_base64", b1}, {"mime_type", "image/png"}},
                {{"image_base64", b2}, {"mime_type", "image/png"}},
                {{"image_base64", b3}, {"mime_type", "image/png"}},
            })},
        };
    }
};

TEST_F(CodingMultiUnitTest, OpenAiRefactorsAllVisibleMethods) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const auto body = build_refactor_body("openai");
    const auto r = http.post_json(base_url() + "/api/chat",
                                  body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200) << r.body.substr(0, 500);
    const auto j = json::parse(r.body);
    ASSERT_TRUE(j["success"].get<bool>()) << j.dump(2);
    expect_all_methods_mentioned(j["content"].get<std::string>());
}

TEST_F(CodingMultiUnitTest, AnthropicRefactorsAllVisibleMethods) {
    if (!live_llm()) GTEST_SKIP() << "HYNI_TESTS_LIVE_LLM not set";
    const auto body = build_refactor_body("anthropic");
    const auto r = http.post_json(base_url() + "/api/chat",
                                  body.dump(), auth_headers());
    ASSERT_EQ(r.status, 200) << r.body.substr(0, 500);
    const auto j = json::parse(r.body);
    ASSERT_TRUE(j["success"].get<bool>()) << j.dump(2);
    expect_all_methods_mentioned(j["content"].get<std::string>());
}
