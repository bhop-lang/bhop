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
