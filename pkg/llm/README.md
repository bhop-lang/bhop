# `pkg/llm`

Portable LLM request, response, tool-calling, and streaming types with wire
clients for:

- **OpenAI Responses API** (`OpenAiResponsesClient`, `/v1/responses`) — works
  with OpenAI `/v1/responses` and `samples/inkling2_server` (supports
  `instructions`, `previous_response_id`, tool calls/outputs, and SSE streaming).
- **OpenAI Chat Completions** (`OpenAiClient`, `/v1/chat/completions`) — works
  with OpenAI, vLLM, Ollama, and other OpenAI-compatible endpoints.
- **Anthropic Messages** (`AnthropicClient`, `/v1/messages`) — supports system
  prompts, tool use/results, and SSE streaming.

`Client.new(protocol, base_url, api_key, chat_profile)` dispatches `complete`
and `stream` to the same adapter. Protocols are `.Responses`, `.Chat` and
`.Messages`. Use `.Standard` unless opting into `.OpenRouter` or `.DeepSeek`
for Chat. Both support `Request.reasoning_effort`. The adapter keeps ordered
OpenRouter `reasoning_details` or concatenated DeepSeek `reasoning_content`
in `ReasoningBlock.replay`. Encrypted Responses items use the same mechanism.
Replay requires matching protocol, profile, endpoint, requested model and
`Request.provider` (a stable provider or account identifier, never a secret).
Set that identifier when sharing history between accounts on one endpoint.
Missing replay provenance is not inferred from the current request.

Keep text, images, reasoning and tool calls in order in `Message.content`.
Each tool result is a separate message with any related images following
its result block. Each protocol lowers these messages into a temporary wire
representation without changing the source conversation.

Use the client streaming method rather than single-event decoder helpers for
whole streams. It delivers each indexed tool fragment, defers completion until
the terminal marker and returns an error on premature EOF. `Done` includes
reported usage. Breaking out of the callback cancels delivery.

Built on `pkg/http` and `pkg/json` with no external dependencies. Run the unit
tests with:

```sh
bhopc test pkg/llm
```

Railgun enables `OpenAiResponsesClient.retry_transient` for both model turns
and context summaries. It retries temporary HTTP rejections (408, 429, 500,
502, 503, 504, 529) and transient connection errors until success or task
cancellation. Waits start at one second and double up to 30 seconds. A longer
`Retry-After` (seconds or GMT HTTP date) takes precedence. Authentication,
recognized hard-quota errors, and failures after successful response headers
are not replayed. A lost connection before headers may still mean the server
received the request. Retries are off by default for other Responses client users.
