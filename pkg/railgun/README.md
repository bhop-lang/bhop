### Editing prompts

Edit the Markdown files in `prompts/` and rebuild Railgun. `@embed_str` includes
these files in the binary; they are not read from the workspace at runtime.
The agent joins `intro.md` (`{{cwd}}`), `system.md`, and optional
`workspace.md` (`{{workspace}}`) with blank lines. Compaction uses
`handover-system.md` (`{{cwd}}`) and appends the transcript to
`handover-request.md`.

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

Files are local plaintext and may contain sensitive text. The recall limit
bounds startup loading, not disk retention. `/clear` does not delete files.
To forget saved recall, remove that workspace's `prompts/` directory with
Railgun stopped; transcripts and logs are separate.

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
