#include <gtest/gtest.h>
#include "tessera/backend/upstream_client.hpp"
#include "tessera/common/correlation.hpp"
#include "tessera/common/json.hpp"
#include <string>

using namespace tessera;

TEST(JsonTest, ParsesAndDumpsNestedObjectsAndArrays) {
  std::string raw = R"({
    "model": "gpt-4o",
    "temperature": 0.5,
    "max_tokens": 128,
    "stream": true,
    "no_cache": false,
    "meta": null,
    "messages": [
      {"role": "system", "content": "Be concise"},
      {"role": "user", "content": "Line1\nLine2 \"quoted\" \\slash \u0041"}
    ]
  })";

  JsonValue parsed;
  std::string err;
  ASSERT_TRUE(JsonValue::Parse(raw, &parsed, &err));
  EXPECT_TRUE(parsed.IsObject());
  EXPECT_EQ(parsed.Find("model")->AsString(), "gpt-4o");
  EXPECT_NEAR(parsed.Find("temperature")->AsDouble(), 0.5, 1e-6);
  EXPECT_EQ(parsed.Find("max_tokens")->AsInt64(), 128);
  EXPECT_TRUE(parsed.Find("stream")->AsBool());
  EXPECT_FALSE(parsed.Find("no_cache")->AsBool());
  EXPECT_TRUE(parsed.Find("meta")->IsNull());

  const JsonValue* msgs = parsed.Find("messages");
  ASSERT_NE(msgs, nullptr);
  ASSERT_TRUE(msgs->IsArray());
  ASSERT_EQ(msgs->AsArray().size(), 2u);
  EXPECT_EQ(msgs->AsArray()[1].Find("content")->AsString(), "Line1\nLine2 \"quoted\" \\slash A");

  // Re-parse dumped JSON cleanly
  std::string dumped = parsed.Dump();
  JsonValue reparsed;
  ASSERT_TRUE(JsonValue::Parse(dumped, &reparsed, &err));
  EXPECT_EQ(reparsed.Find("messages")->AsArray()[1].Find("content")->AsString(),
            "Line1\nLine2 \"quoted\" \\slash A");
}

TEST(JsonTest, ParsesUtf16SurrogatePairsToUtf8) {
  JsonValue val;
  std::string err;
  ASSERT_TRUE(JsonValue::Parse(R"({"emoji":"\uD83D\uDE00"})", &val, &err));
  EXPECT_EQ(val.Find("emoji")->AsString(), "\xF0\x9F\x98\x80");
}

TEST(JsonTest, RejectsMalformedTruncatedAndOverNestedInputs) {
  JsonValue val;
  std::string err;

  EXPECT_FALSE(JsonValue::Parse("", &val, &err));
  EXPECT_FALSE(JsonValue::Parse("{\"a\":", &val, &err));
  EXPECT_FALSE(JsonValue::Parse("{\"a\":1} trailing", &val, &err));
  EXPECT_FALSE(JsonValue::Parse("[1, 2,]", &val, &err));
  EXPECT_FALSE(JsonValue::Parse("\"unterminated", &val, &err));
  EXPECT_FALSE(JsonValue::Parse("{\"a\":\"\n\"}", &val, &err));  // unescaped control char
  EXPECT_FALSE(JsonValue::Parse("{\"a\":\"\\u12Z4\"}", &val, &err));

  // Exceeding depth limit fails safely without stack overflow
  std::string deep(100, '[');
  deep.append(100, ']');
  EXPECT_FALSE(JsonValue::Parse(deep, &val, &err, 32));
}

TEST(JsonTest, OpenAIChatRequestAndResponseRoundtrip) {
  std::string openai_req = R"({
    "model": "llama3.2",
    "messages": [
      {"role": "user", "content": "Explain caching"}
    ],
    "temperature": 0.2,
    "max_tokens": 256,
    "stream": true,
    "no_cache": true,
    "correlation_id": "cid-json-1"
  })";

  ChatCompletionRequest req;
  Status st = json_codec::ParseOpenAIChatRequest(openai_req, &req);
  ASSERT_TRUE(st.ok());
  EXPECT_EQ(req.model, "llama3.2");
  ASSERT_EQ(req.messages.size(), 1u);
  EXPECT_EQ(req.messages[0].role, "user");
  EXPECT_EQ(req.messages[0].content, "Explain caching");
  ASSERT_TRUE(req.temperature.has_value());
  EXPECT_NEAR(*req.temperature, 0.2f, 1e-4f);
  ASSERT_TRUE(req.max_tokens.has_value());
  EXPECT_EQ(*req.max_tokens, 256u);
  EXPECT_TRUE(req.stream);
  EXPECT_TRUE(req.no_cache);
  EXPECT_EQ(req.correlation_id, "cid-json-1");

  // Type mismatch returns InvalidArgument
  ChatCompletionRequest bad_req;
  EXPECT_EQ(json_codec::ParseOpenAIChatRequest(R"({"model":123})", &bad_req).code,
            StatusCode::INVALID_ARGUMENT);
  EXPECT_EQ(json_codec::ParseOpenAIChatRequest(R"({"model":"x","messages":"bad"})", &bad_req).code,
            StatusCode::INVALID_ARGUMENT);

  // OpenAI Response serialization & SSE chunk serialization
  ChatCompletionResponse resp;
  resp.id = "cmpl-test";
  resp.created = 1700000000;
  resp.model = "llama3.2";
  resp.correlation_id = "cid-json-1";
  resp.cache_hit = true;
  resp.cache_tier = "exact";
  resp.choices.push_back(Choice{.index = 0, .message = ChatMessage{.role = "assistant", .content = "Hello!"}, .finish_reason = "stop"});
  resp.usage = Usage{.prompt_tokens = 10, .completion_tokens = 2, .total_tokens = 12};

  std::string openai_json = json_codec::SerializeOpenAIChatResponse(resp);
  JsonValue parsed_resp;
  ASSERT_TRUE(JsonValue::Parse(openai_json, &parsed_resp));
  EXPECT_EQ(parsed_resp.Find("object")->AsString(), "chat.completion");
  EXPECT_EQ(parsed_resp.Find("choices")->AsArray()[0].Find("message")->Find("content")->AsString(), "Hello!");

  std::string sse_chunk = json_codec::SerializeOpenAISseChunk(resp, "", "Hello!", "");
  JsonValue parsed_chunk;
  ASSERT_TRUE(JsonValue::Parse(sse_chunk, &parsed_chunk));
  EXPECT_EQ(parsed_chunk.Find("object")->AsString(), "chat.completion.chunk");
  EXPECT_EQ(parsed_chunk.Find("choices")->AsArray()[0].Find("delta")->Find("content")->AsString(), "Hello!");
}

TEST(JsonTest, UpstreamSerializeAndParseHandlesEscapesDecoysAndErrors) {
  UpstreamRequest up_req;
  up_req.model = "vendor/\"special\"\\model\n1";
  up_req.temperature = 0.3f;
  up_req.max_tokens = 64;
  up_req.messages.push_back(ChatMessage{
      .role = "user\trole",
      .content = std::string("Quote \"hi\" ctrl:\x01\x1f emoji:\xF0\x9F\x98\x80"),
      .name = "alice\"1",
  });

  std::string serialized = HttpUpstreamClient::SerializeOpenAIRequest(up_req);
  JsonValue parsed_req;
  ASSERT_TRUE(JsonValue::Parse(serialized, &parsed_req));
  EXPECT_EQ(parsed_req.Find("model")->AsString(), up_req.model);
  EXPECT_EQ(parsed_req.Find("messages")->AsArray()[0].Find("role")->AsString(), up_req.messages[0].role);
  EXPECT_EQ(parsed_req.Find("messages")->AsArray()[0].Find("content")->AsString(), up_req.messages[0].content);
  EXPECT_EQ(parsed_req.Find("messages")->AsArray()[0].Find("name")->AsString(), "alice\"1");

  // Decoy "content": inside reasoning field must not shadow choices[0].message.content
  std::string upstream_ok =
      R"({"id":"x","model":"m1","reasoning":"\"content\":\"DECOY\"","choices":[{"message":{"role":"assistant","content":"Real \"answer\"\nline2"}}],"usage":{"prompt_tokens":11,"completion_tokens":7,"total_tokens":18}})";
  UpstreamResponse r1 = HttpUpstreamClient::ParseOpenAIResponse(200, upstream_ok, 12.5);
  EXPECT_EQ(r1.status_code, 200);
  EXPECT_EQ(r1.model, "m1");
  EXPECT_EQ(r1.completion_text, "Real \"answer\"\nline2");
  EXPECT_EQ(r1.prompt_tokens, 11u);
  EXPECT_EQ(r1.completion_tokens, 7u);
  EXPECT_EQ(r1.total_tokens, 18u);

  // Empty choices array does not crash
  UpstreamResponse empty_choices =
      HttpUpstreamClient::ParseOpenAIResponse(200, R"({"model":"m1","choices":[]})", 5.0);
  EXPECT_EQ(empty_choices.status_code, 200);
  EXPECT_TRUE(empty_choices.completion_text.empty());

  // Malformed or over-nested 2xx JSON fails closed with 502
  UpstreamResponse bad_2xx = HttpUpstreamClient::ParseOpenAIResponse(200, "{truncated", 1.0);
  EXPECT_EQ(bad_2xx.status_code, 502);
  std::string deep(100, '[');
  deep.append(100, ']');
  UpstreamResponse deep_2xx = HttpUpstreamClient::ParseOpenAIResponse(200, deep, 1.0);
  EXPECT_EQ(deep_2xx.status_code, 502);

  // Error JSON extraction & non-JSON 5xx HTML fallback
  UpstreamResponse err_json =
      HttpUpstreamClient::ParseOpenAIResponse(429, R"({"error":{"message":"Quota hit","type":"rate_limit"}})", 2.0);
  EXPECT_EQ(err_json.status_code, 429);
  EXPECT_EQ(err_json.error_message, "Quota hit");

  UpstreamResponse err_html =
      HttpUpstreamClient::ParseOpenAIResponse(503, "<html><body>503 Service Unavailable</body></html>", 2.0);
  EXPECT_EQ(err_html.status_code, 503);
  EXPECT_NE(err_html.error_message.find("503"), std::string::npos);
}

TEST(TraceContextTest, ParsesValidTraceparentAndRejectsMalformed) {
  TraceContext ctx;
  ASSERT_TRUE(TraceContext::ParseTraceparent(
      "00-4BF92F3577B34DA6A3CE929D0E0E4736-00F067AA0BA902B7-01", &ctx));
  EXPECT_EQ(ctx.trace_id, "4bf92f3577b34da6a3ce929d0e0e4736");
  EXPECT_EQ(ctx.span_id, "00f067aa0ba902b7");
  EXPECT_EQ(ctx.trace_flags, "01");
  EXPECT_EQ(ctx.traceparent, "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");

  // Reject all-zero trace_id, bad version, or CRLF injection
  EXPECT_FALSE(TraceContext::ParseTraceparent(
      "00-00000000000000000000000000000000-00f067aa0ba902b7-01", &ctx));
  EXPECT_FALSE(TraceContext::ParseTraceparent(
      "01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", &ctx));
  EXPECT_FALSE(TraceContext::ParseTraceparent(
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\nEvil: 1", &ctx));

  TraceContext generated = TraceContext::ParseOrGenerate("invalid");
  EXPECT_EQ(generated.traceparent.size(), 55u);
  EXPECT_TRUE(TraceContext::ParseTraceparent(generated.traceparent, nullptr));
}
