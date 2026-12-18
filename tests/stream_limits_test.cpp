// Regression tests for bounded response buffers (ARN Core 2.0 Stage 0).
//
// An unterminated SSE stream, an oversized JSON body or a huge error body must
// not grow memory without bound, must fail with an understandable error and
// must not be retried. Ordinary streaming must be unaffected.

#include "arn/core/net/http_client.hpp"
#include "arn/core/net/sse_decoder.hpp"
#include "arn/core/provider/openai_provider.hpp"
#include "arn/core/tool/tool_registry.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace net = arn::core::net;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// ---- SseDecoder ---------------------------------------------------------------

std::vector<std::string> decode_whole(std::string_view input, std::size_t limit) {
    std::vector<std::string> events;
    net::SseDecoder decoder(limit);
    decoder.push(input, [&](std::string_view event) { events.emplace_back(event); });
    decoder.finish([&](std::string_view event) { events.emplace_back(event); });
    return events;
}

std::vector<std::string> decode_bytewise(std::string_view input, std::size_t limit) {
    std::vector<std::string> events;
    net::SseDecoder decoder(limit);
    for (const char byte : input)
        decoder.push(std::string_view(&byte, 1),
                     [&](std::string_view event) { events.emplace_back(event); });
    decoder.finish([&](std::string_view event) { events.emplace_back(event); });
    return events;
}

void test_decoder_normal_streams_unchanged() {
    const std::string input =
        "data: one\n\n"
        "data: two\r\n\r\n"
        "event: x\ndata: a\ndata: b\n\n"
        ": comment only\n\n"
        "data:\ndata: after-empty\n\n"
        "data: tail";
    const std::vector<std::string> expected = {"one", "two", "a\nb", "after-empty", "tail"};
    check(decode_whole(input, net::default_max_sse_event_bytes) == expected, "decoder: whole input");
    check(decode_bytewise(input, net::default_max_sse_event_bytes) == expected,
          "decoder: byte-by-byte input");

    // Callbacks taking const std::string& keep working.
    net::SseDecoder decoder;
    std::string got;
    decoder.push("data: legacy\n\n", [&](const std::string& event) { got = event; });
    check(got == "legacy", "decoder: const std::string& callback");
}

void test_decoder_limit_does_not_break_long_streams() {
    // 10 MiB of complete 1 KiB events with a 4 KiB limit: nothing overflows.
    const std::string event = "data: " + std::string(1024, 'x') + "\n\n";
    net::SseDecoder decoder(4096);
    std::size_t delivered = 0;
    for (int i = 0; i < 10 * 1024; ++i)
        check(decoder.push(event, [&](std::string_view data) { delivered += data.size(); }),
              "decoder: complete events never overflow");
    check(!decoder.overflowed() && delivered == 10u * 1024u * 1024u,
          "decoder: all events delivered under a small limit");

    // An event exactly at the limit is still accepted when it terminates.
    net::SseDecoder exact(64);
    std::string payload(58, 'y'); // "data: " (6) + 58 = 64 bytes pending
    std::string out;
    check(exact.push("data: " + payload, [&](std::string_view e) { out = e; }),
          "decoder: event at the limit buffered");
    check(exact.push("\n\n", [&](std::string_view e) { out = e; }) && out == payload,
          "decoder: event at the limit delivered");
}

void test_decoder_unterminated_stream_is_bounded() {
    net::SseDecoder decoder(64 * 1024);
    std::vector<std::string> events;
    const auto collect = [&](std::string_view e) { events.emplace_back(e); };
    check(decoder.push("data: before\n\n", collect), "decoder: normal event first");
    const std::string chunk(1024, 'z');
    check(decoder.push("data: ", collect), "decoder: start of the unterminated event");
    int accepted = 0;
    while (decoder.push(chunk, collect))
        check(++accepted < 1000, "decoder: unterminated input never stopped");
    check(decoder.overflowed(), "decoder: overflow reported");
    check(accepted <= 64, "decoder: stopped near the limit, after " + std::to_string(accepted) + " KiB");
    check(!decoder.push("\n\ndata: later\n\n", collect), "decoder: input ignored after overflow");
    decoder.finish(collect);
    check(events == std::vector<std::string>{"before"},
          "decoder: only the event before the overflow was delivered");
}

// ---- stream_post against a loopback server --------------------------------------

class Server {
public:
    using Handler = std::function<void(const httplib::Request&, httplib::Response&)>;
    explicit Server(Handler handler) {
        server_.Post(R"(/.*)", [this, handler](const httplib::Request& req, httplib::Response& res) {
            ++requests;
            handler(req, res);
        });
        port_ = server_.bind_to_any_port("127.0.0.1");
        check(port_ > 0, "server bind");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~Server() {
        server_.stop();
        thread_.join();
    }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::atomic<int> requests{0};

private:
    httplib::Server server_;
    int port_{0};
    std::thread thread_;
};

// Streams `total` bytes in 4 KiB chunks; never sends a blank line unless
// `terminated` is set, in which case every chunk is a complete event.
Server::Handler endless(std::size_t total, bool terminated, std::atomic<std::size_t>* sent = nullptr) {
    return [=](const httplib::Request&, httplib::Response& res) {
        res.set_chunked_content_provider(
            "text/event-stream",
            [=, written = std::size_t{0}](std::size_t, httplib::DataSink& sink) mutable {
                if (written >= total) {
                    sink.done();
                    return true;
                }
                std::string chunk = terminated ? "data: " + std::string(4084, 'e') + "\n\n"
                                   : (written == 0 ? "data: " + std::string(4090, 'e')
                                                   : std::string(4096, 'e'));
                written += chunk.size();
                if (sent)
                    *sent += chunk.size();
                return sink.write(chunk.data(), chunk.size());
            });
    };
}

struct PostResult {
    httplib::Result result;
    std::string error_body;
    std::string limit_error;
    std::size_t delivered{0};
};

PostResult post(Server& server, const net::StreamLimits& limits) {
    httplib::Client client(server.endpoint());
    client.set_read_timeout(30, 0);
    PostResult out;
    bool received = false;
    out.result = net::stream_post(
        client, "/v1/chat/completions", {}, "{}",
        [&](std::string_view event) { out.delivered += event.size(); }, out.error_body, received,
        nullptr, limits, &out.limit_error);
    return out;
}

void test_stream_post_unterminated_sse() {
    std::atomic<std::size_t> sent{0};
    Server server(endless(std::size_t{64} * 1024 * 1024, false, &sent));
    auto out = post(server, {.max_sse_event_bytes = 1024 * 1024});
    check(!out.result && out.result.error() == httplib::Error::Canceled,
          "unterminated: request aborted");
    check(out.limit_error.find("exceeded") != std::string::npos,
          "unterminated: readable limit error: " + out.limit_error);
    check(!net::should_retry(out.result), "unterminated: never retried");
    check(sent.load() < std::size_t{32} * 1024 * 1024,
          "unterminated: client stopped reading long before the 64 MiB stream ended");
}

void test_stream_post_normal_stream_unaffected() {
    Server server(endless(std::size_t{8} * 1024 * 1024, true));
    auto out = post(server, {.max_sse_event_bytes = 64 * 1024});
    check(out.result && out.result->status == 200, "normal: request succeeds");
    check(out.limit_error.empty(), "normal: no limit error");
    check(out.delivered >= std::size_t{7} * 1024 * 1024, "normal: all events delivered");
}

void test_stream_post_error_body_is_capped() {
    Server server([](const httplib::Request&, httplib::Response& res) {
        res.status = 500;
        res.set_content(std::string(2 * 1024 * 1024, 'E'), "text/plain");
    });
    auto out = post(server, {});
    check(out.result && out.result->status == 500, "error body: HTTP status still reported");
    check(out.error_body.size() == net::default_max_error_body_bytes,
          "error body: capped at 64 KiB, got " + std::to_string(out.error_body.size()));
    check(out.limit_error.empty(), "error body: truncation is not a limit failure");
}

void test_stream_post_json_body_limit() {
    Server server([](const httplib::Request&, httplib::Response& res) {
        res.set_content(std::string(2 * 1024 * 1024, ' ') + "{}", "application/json");
    });
    auto out = post(server, {.max_json_body_bytes = 1024 * 1024});
    check(!out.result && out.limit_error.find("response body exceeded") != std::string::npos,
          "json body: oversized body rejected");
    check(out.delivered == 0, "json body: nothing delivered");

    auto ok = post(server, {});
    check(ok.result && ok.result->status == 200 && ok.limit_error.empty(),
          "json body: default limit accepts 2 MiB");
}

// ---- Provider level ------------------------------------------------------------

class TestOpenAiProvider final : public arn::core::OpenAiCompatibleProvider {
public:
    explicit TestOpenAiProvider(std::string endpoint)
        : OpenAiCompatibleProvider({.endpoint = std::move(endpoint), .api_path_prefix = "/v1"}) {}
    arn::core::ProviderType type() const noexcept override { return arn::core::ProviderType::custom; }
    std::string_view name() const noexcept override { return "Test"; }
    std::string preferred_model(const std::vector<std::string>&) const override { return "m"; }
};

void test_provider_reports_limit_and_does_not_retry() {
    Server server(endless(std::size_t{64} * 1024 * 1024, false));
    TestOpenAiProvider provider(server.endpoint());
    provider.set_stream_limits({.max_sse_event_bytes = 256 * 1024});
    const arn::core::ToolRegistry tools;
    const auto turn = provider.start_turn("k", "m", "", "hi", tools);
    check(!turn.ok && !turn.cancelled, "provider: turn fails without claiming cancellation");
    check(turn.error_message.find("response rejected") != std::string::npos &&
              turn.error_message.find("exceeded") != std::string::npos,
          "provider: understandable error: " + turn.error_message);
    check(server.requests.load() == 1, "provider: a limit failure is not retried");
}

} // namespace

int main() {
    try {
        test_decoder_normal_streams_unchanged();
        test_decoder_limit_does_not_break_long_streams();
        test_decoder_unterminated_stream_is_bounded();
        test_stream_post_unterminated_sse();
        test_stream_post_normal_stream_unaffected();
        test_stream_post_error_body_is_capped();
        test_stream_post_json_body_limit();
        test_provider_reports_limit_and_does_not_retry();
        std::cout << "All stream limit tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "stream limit test failed: " << error.what() << '\n';
        return 1;
    }
}
