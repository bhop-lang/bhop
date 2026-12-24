### Inference protocols

Responses remains the default. ChatGPT login always uses Responses. Select another
protocol for one session with an explicit URL and model (or `RAILGUN_URL` and
`RAILGUN_MODEL`). Use `RAILGUN_API_KEY` for authenticated HTTPS endpoints.

```sh
railgun --protocol chat --url http://localhost:8080/v1 --model local
railgun --protocol chat --chat-profile openrouter --url https://openrouter.ai/api/v1 --model "$MODEL" --reasoning high
railgun --protocol chat --chat-profile deepseek --url https://api.deepseek.com --model "$MODEL" --reasoning high
railgun --protocol messages --url https://api.anthropic.com --model "$MODEL"
```

Chat profiles are opt-in. Standard Chat sends neither provider's reasoning
extensions. The same client handles the agent and compaction. Ad hoc Chat and
Messages sessions do not replace the saved Responses settings.

### Named providers

Open `/provider` and select a **+ Add** row. Enter a name, base URL and API
key (blank for no auth). Railgun uses those settings to load the same searchable
picker as `/model`. Select a model and press Enter to save and switch, or press
Tab to enter an unlisted ID. If no catalog is available, Railgun asks for the
ID directly. Esc cancels without saving. Each named provider remembers its own
model, reasoning effort and context window across switches and restarts.

For a saved provider or Custom Responses, highlight the row and press **e**
to edit the key without switching
providers. Check the endpoint, then paste the new key and press Enter. Saving
an empty field removes authentication. Esc cancels without changing the key.

The input is masked and never prefilled. Keys are saved **in plaintext** in
`$RAILGUN_HOME/config.json` (default `~/.railgun/config.json`), written with
owner-only permissions (`0600`). Keep this file out of source control and
shared backups. Editing the active provider takes effect on the next request.

Alternatively, add `providers` to `$RAILGUN_HOME/config.json` (default `~/.railgun/config.json`).
Keep existing `chatgpt` and `custom` settings. For example:

```json
{
  "provider": "local",
  "providers": [
    {"name": "local", "protocol": "chat", "base_url": "http://localhost:8080/v1", "model": "local", "context_window": 32000},
    {"name": "router", "protocol": "chat", "chat_profile": "openrouter", "base_url": "https://openrouter.ai/api/v1", "api_key": "your-api-key", "model": "your-model", "reasoning_effort": "high"},
    {"name": "claude", "protocol": "messages", "base_url": "https://api.anthropic.com", "api_key_env": "ANTHROPIC_API_KEY", "model": "your-model"}
  ]
}
```

Use unique lowercase names other than `custom` and `chatgpt`. Protocols are
`responses`, `chat` and `messages`; Chat profiles are `standard` (default),
`deepseek` and `openrouter`. `context_window` sets the compaction threshold
(minimum 32000, default 160000), not the maximum generated output length.
Authenticated named endpoints require HTTPS. Set `api_key` directly or use
`api_key_env` for an environment variable reference. A nonempty `api_key`
takes precedence. Saving a key in the picker replaces the reference.

Start with `railgun --provider router` or pick an entry with `/provider`.
Named profiles ignore `RAILGUN_API_KEY`. Do not combine `--provider` with
`RAILGUN_URL`, endpoint, protocol, ChatGPT or `--api-key` overrides. The picker saves the
active provider; `/model` and `/context` update its settings independently.

`/model` lists models alphabetically by ID. Type or paste any part of an ID
or display name to filter the list, ignoring case. Backspace edits the search
and Ctrl+U clears it. Use ↑/↓ to select a model, ←/→ to adjust reasoning,
Enter to save, or Esc to cancel.
Switching preserves the conversation: **the next prompt sends the active
history, including tool outputs and images, to the selected endpoint**. Use
`/clear` before switching if that history should not be shared. Provider-specific
reasoning stays with the original protocol, endpoint, profile, model and
provider. Changing an API key also disables replay of earlier private data;
Railgun stores a fingerprint, not the key. ChatGPT uses the account ID so a
token refresh does not break continuity. Old archives without a matching
identity still supply visible messages and tool results.

### Reasoning across tool calls and restarts

- Responses requests encrypted reasoning and replays returned items in output
  order, including assistant phases. Official stateless requests do not rely on
  server storage. Compatible servers can also return IDs for stored items.
- Messages echoes signed and redacted thinking only if the preceding history,
  system prompt and tools still match. Compaction can invalidate signatures.
- Chat echoes returned plaintext in its original field. DeepSeek uses
  `reasoning_content`; OpenRouter prefers ordered `reasoning_details`.

The conversation archive can contain **plaintext reasoning**. Railgun omits
reasoning from compaction prompts and transcript recovery. If a provider
rejects a signature or expired item before streaming begins, Railgun first
tries the structured conversation without prior replay. It does not rerun
completed tools or erase replay data from the saved history.

### Resuming a conversation

By default a restart loads settings, not conversation history. To fork a saved
conversation, use the filename without `.jsonl` from this working directory's
workspace `conversations/` directory:

```sh
railgun --resume "$ID"
railgun --resume "$ID" --provider claude --prompt 'What remains to be done?'
```

This restores active context and todos into a new session, leaving the source
untouched. The next prompt sends that context to the selected provider. Old
tool calls are not executed. Missing results are marked **execution status
unknown**: check for side effects before asking to retry. An unterminated
final record is ignored; corrupt complete records and unknown versions are
rejected. Restore reads at most 256 MiB. For older text-only sessions use
`/continue`, which still works from readable transcripts and logs.

### Editing prompts

Edit the Markdown files in `prompts/` and rebuild Railgun. `@embed_str` includes
these files in the binary; they are not read from the workspace at runtime.
The agent joins `intro.md` (`{{cwd}}`), optional `workspace.md` (`{{workspace}}`),
and `system.md` with blank lines so the approach comes last. Compaction uses
`handover-system.md` (`{{cwd}}`) and appends the transcript to
`handover-request.md`.

### Wire tracing

Set `RAILGUN_TRACE_WIRE` to inspect Responses API wire metadata (JSONL, no
credentials or tokens):

- `RAILGUN_TRACE_WIRE=stderr` (or `1`) for headless `--prompt` runs.
- `RAILGUN_TRACE_WIRE=/path/to/wire.jsonl` for TUI-safe file logging.

Each line records request/stream metadata including `layout_used`,
`layout_source` (`completed` vs `output_item_done`), `encrypted_content_sent`,
`encrypted_received`, `phase_commentary_sent`, `phase_final_sent`, and API
`input_tokens` / `output_tokens`.

### Local Bash guardrails

Railgun checks Bash calls locally before execution. It does not ask a second
model or prompt the operator. Unrecognized commands run normally. A match
withholds the whole invocation and returns guidance to the agent.

Checks cover common recursive or wildcard deletions, recursive permission
changes, destructive Git commands, writes to sensitive home paths, nested
execution in inline scripts, downloads piped to interpreters and recognizable
literal credentials. Detected credentials cause Bash arguments to be replaced
before conversation history, transcript recording and tool display. This is
not a general secret scrubber for messages, files or tool output. The personal
path check also applies to `write_file` and `edit_file`.

For necessary bulk changes, write an inspectable script that validates its
targets, defaults to a dry run and requires explicit application. Inspect the
preview first. This workflow is guidance, not enforcement. The scanner is not
a sandbox or a full shell parser: it may flag examples, miss expansions or
symlinks, and cannot see what external scripts or build targets do.

### Multiline input

Press **Enter** to send. **Shift+Enter** inserts a line break when the terminal
reports Shift separately. If your terminal sends the same key for both, use
**Ctrl+J** instead. This depends on the terminal, not just the operating system.

Use your terminal’s normal paste shortcut for text. In a terminal with bracketed
paste, the entire paste stays editable, including blank lines and a final line
break. Press **Enter** separately when ready to send.

From an empty prompt, **Up** opens history. While the title shows **History**,
**Up/Down** step through whole prompts, even multiline ones. Up stops at the
oldest entry; Down past the newest returns to the empty prompt.

Use **Left/Right**, **Home/End**, or an editing command to make a recalled
prompt your draft. The title returns to **Prompt**. **Up/Down** now move
between visible rows, including wrapped text, and stop at either edge. Clear
the draft to browse history again.

**Home/Ctrl+A** and **End/Ctrl+E** move to the start and end of the current
line. **Ctrl+U** cuts back to its start; **Ctrl+K** cuts to its end, or removes
just the newline if already at the end. **Ctrl+Y** restores the last cut.

### Workspace history

Each new TUI loads up to 200 recent prompts (4 MiB total) from the canonical
working directory's workspace under `$RAILGUN_HOME/workspaces/` (default
`~/.railgun/workspaces/`). Open windows keep their own snapshot plus their
own submissions. Recall does not populate the model's conversation context.

- `prompts/` stores submitted text, including `--prompt` and original slash
  requests, not images, expanded skills or unsent drafts. Each prompt is
  published by renaming a private temporary file. Leftover `.tmp` files are
  ignored. Earlier transcripts are not imported into recall.
- `transcripts/<id>.txt` and `logs/<id>.log` belong to one conversation.
  A fresh run or `/clear` starts a new ID. Concurrent runs never append to
  each other's files. A killed run can leave a partial transcript or log.

- `conversations/<id>.jsonl` stores version 1 structured checkpoints. Each
  completed assistant turn and tool result is saved separately. Compaction
  replaces the active context with a handover and retained tail, but earlier
  records remain on disk. Unlike transcripts, archives can include expanded
  skills, images, tool outputs and private reasoning replay data. The directory
  is mode `0700` and files are `0600`; only resume trusted local archives.

Files are local plaintext and may contain sensitive text. The recall limit
bounds startup loading, not disk retention. `/clear` does not delete files.
To forget saved recall, remove that workspace's `prompts/` directory with
Railgun stopped; transcripts, logs and conversation archives are separate.

### Images in the prompt

Copy a screenshot, focus Railgun’s prompt, and press **Ctrl+V**. Railgun reads the
clipboard on the machine where it is running (macOS pasteboard, `wl-paste` on
Wayland, or `xclip` on X11). Alternatively, use your terminal’s normal paste to
insert the path of a local PNG, JPEG, GIF, or WebP file. Other pasted text stays
in the editor.

Images appear above the prompt. Click the red **×** next to an image to remove
it, or press **Enter** to send the remaining images with or without text. A
prompt can contain up to four images of up to 8 MiB each. Sending an image
shares its contents with the configured model; use a vision-capable Responses
endpoint. The agent can also inspect an image from disk with `load_image(path,
reason)`.

### Conversation todos

`todo_set(todos, reason)` replaces the whole list. Each item has two string
fields, for example `{"status":"pending","text":"Review the diff"}`. Pass `[]`
to clear it. `todo_get(reason)` reads the current list without changing it.
The list belongs to the current conversation: it survives turns and automatic
compaction, but starting a new conversation clears it. A nonempty list appears
after the compaction summary and before the verbatim conversation tail.

For multi-step work, use `pending` and `in_progress` while working. Only `done`
and `blocked` are terminal. If a normal reply ends without tool calls and any
item has another status, Railgun sends an automatic user message asking the
agent to continue or update the list. By default there is no turn limit
(`--max-turns -1`). Set a positive limit such as `--max-turns 24` to cap
model requests per prompt, including follow-ups.
Cancellation, errors and token limits do not trigger this reminder.

### Agent skills

Start a prompt with `/<skill-name>` to load a skill and optionally follow it
with a request, in the TUI or with `--prompt`. For example:

```text
/continue Check whether our tests cover the changes we made last time.
/code-review Focus on the staged changes.
/check-docs Verify the new examples.
```

`/continue` tells the agent to read recent workspace history and logs, then
check the current branch, commits and working tree. By itself it asks for a
short handover and suggested next step. Existing UI commands take precedence;
unknown names and paths remain ordinary prompts.

Place a `SKILL.md` in `.agents/skills/<name>/` under the current working
directory or your home directory. Start it with YAML frontmatter containing
`name` (matching the directory) and `description`, then write the instructions
in Markdown. For example, `.agents/skills/check-docs/SKILL.md`:

```markdown
---
name: check-docs
description: Check code examples when reviewing documentation changes.
---
Compare each changed example with the corresponding public API and tests.
```

`list_skills(reason)` returns names and descriptions; `load_skill(name, reason)`
reads one skill without running its scripts. A valid project skill wins over a
user skill of the same name. Disk discovery uses the native YAML-with-sanity profile (`pkg/yaml`), skips malformed
or unsupported frontmatter, and limits each file to 128 KiB. No Ruby runtime or
external parser is required. The reserved `code-review` and `continue` skills are embedded.
