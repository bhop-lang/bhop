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
