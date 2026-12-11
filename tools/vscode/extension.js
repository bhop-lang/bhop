"use strict";

const vscode = require("vscode");
const cp = require("child_process");

class BhopLspClient {
  constructor(diagnostics) {
    this.diagnostics = diagnostics;
    this.proc = null;
    this.nextId = 1;
    this.pending = new Map();
    this.buffer = Buffer.alloc(0);
    this.initialized = false;
    this.starting = null;
    this.warnedMissing = false;
  }

  compilerPath() {
    return vscode.workspace.getConfiguration("bhop").get("compiler") || "bhopc";
  }

  ensureStarted() {
    if (this.proc && this.initialized) {
      return Promise.resolve(true);
    }
    if (this.starting) {
      return this.starting;
    }
    this.starting = new Promise((resolve) => {
      const cmd = this.compilerPath();
      const proc = cp.spawn(cmd, ["lsp"], { stdio: ["pipe", "pipe", "pipe"] });
      this.proc = proc;
      this.buffer = Buffer.alloc(0);
      this.initialized = false;

      proc.on("error", (err) => {
        if (err.code === "ENOENT" && !this.warnedMissing) {
          this.warnedMissing = true;
          vscode.window.showWarningMessage(
            `BunnyHopper LSP: '${cmd}' not found on PATH (configure 'bhop.compiler').`
          );
        }
        this.proc = null;
        this.starting = null;
        resolve(false);
      });

      proc.on("exit", () => {
        for (const [, p] of this.pending) p.resolve(null);
        this.pending.clear();
        this.proc = null;
        this.initialized = false;
        this.starting = null;
      });

      proc.stdout.on("data", (chunk) => this.onData(chunk));

      this.requestRaw("initialize", {
        processId: process.pid,
        rootUri: null,
        capabilities: {},
      }).then((res) => {
        if (!res) {
          this.starting = null;
          resolve(false);
          return;
        }
        this.notifyRaw("initialized", {});
        this.initialized = true;
        this.starting = null;
        resolve(true);
      });
    });
    return this.starting;
  }

  sendFrame(obj) {
    if (!this.proc || !this.proc.stdin.writable) return;
    const body = Buffer.from(JSON.stringify(obj), "utf8");
    const header = Buffer.from(`Content-Length: ${body.length}\r\n\r\n`, "ascii");
    this.proc.stdin.write(Buffer.concat([header, body]));
  }

  requestRaw(method, params) {
    return new Promise((resolve) => {
      const id = this.nextId++;
      this.pending.set(id, { resolve });
      this.sendFrame({ jsonrpc: "2.0", id, method, params });
    });
  }

  notifyRaw(method, params) {
    this.sendFrame({ jsonrpc: "2.0", method, params });
  }

  async request(method, params) {
    if (!(await this.ensureStarted())) return null;
    return this.requestRaw(method, params);
  }

  async notify(method, params) {
    if (!(await this.ensureStarted())) return;
    this.notifyRaw(method, params);
  }

  onData(chunk) {
    this.buffer = Buffer.concat([this.buffer, chunk]);
    for (;;) {
      const sep = this.buffer.indexOf("\r\n\r\n");
      if (sep < 0) return;
      const header = this.buffer.slice(0, sep).toString("ascii");
      const m = /Content-Length:\s*(\d+)/i.exec(header);
      if (!m) {
        this.buffer = this.buffer.slice(sep + 4);
        continue;
      }
      const len = parseInt(m[1], 10);
      const total = sep + 4 + len;
      if (this.buffer.length < total) return;
      const body = this.buffer.slice(sep + 4, total).toString("utf8");
      this.buffer = this.buffer.slice(total);
      try {
        this.onMessage(JSON.parse(body));
      } catch (_) {
        // ignore malformed frame
      }
    }
  }

  onMessage(msg) {
    if (msg.id !== undefined && this.pending.has(msg.id)) {
      const { resolve } = this.pending.get(msg.id);
      this.pending.delete(msg.id);
      resolve(msg.result !== undefined ? msg.result : null);
      return;
    }
    if (msg.method === "textDocument/publishDiagnostics" && msg.params) {
      const uri = vscode.Uri.parse(msg.params.uri);
      const items = (msg.params.diagnostics || []).map((d) => {
        const range = new vscode.Range(
          d.range.start.line,
          d.range.start.character,
          d.range.end.line,
          d.range.end.character
        );
        const sev =
          d.severity === 2
            ? vscode.DiagnosticSeverity.Warning
            : vscode.DiagnosticSeverity.Error;
        const diag = new vscode.Diagnostic(range, d.message || "", sev);
        diag.source = d.source || "bhopc";
        if (d.code) diag.code = d.code;
        return diag;
      });
      this.diagnostics.set(uri, items);
    }
  }

  stop() {
    if (!this.proc) return;
    try {
      this.notifyRaw("exit", null);
      this.proc.kill();
    } catch (_) {}
    this.proc = null;
    this.initialized = false;
  }
}

function activate(context) {
  const diagnostics = vscode.languages.createDiagnosticCollection("bhop");
  const client = new BhopLspClient(diagnostics);
  context.subscriptions.push(diagnostics, { dispose: () => client.stop() });

  const openDoc = (doc) => {
    if (doc.languageId !== "bhop") return;
    client.notify("textDocument/didOpen", {
      textDocument: {
        uri: doc.uri.toString(),
        languageId: "bhop",
        version: doc.version,
        text: doc.getText(),
      },
    });
  };

  for (const doc of vscode.workspace.textDocuments) openDoc(doc);

  context.subscriptions.push(
    vscode.workspace.onDidOpenTextDocument(openDoc),
    vscode.workspace.onDidChangeTextDocument((e) => {
      if (e.document.languageId !== "bhop") return;
      client.notify("textDocument/didChange", {
        textDocument: { uri: e.document.uri.toString(), version: e.document.version },
        contentChanges: [{ text: e.document.getText() }],
      });
    }),
    vscode.workspace.onDidSaveTextDocument((doc) => {
      if (doc.languageId !== "bhop") return;
      client.notify("textDocument/didSave", {
        textDocument: { uri: doc.uri.toString() },
        text: doc.getText(),
      });
    }),
    vscode.workspace.onDidCloseTextDocument((doc) => {
      if (doc.languageId !== "bhop") return;
      client.notify("textDocument/didClose", {
        textDocument: { uri: doc.uri.toString() },
      });
    }),
    vscode.languages.registerDocumentFormattingEditProvider("bhop", {
      async provideDocumentFormattingEdits(document) {
        const edits = await client.request("textDocument/formatting", {
          textDocument: { uri: document.uri.toString() },
          options: { tabSize: 4, insertSpaces: true },
        });
        if (!Array.isArray(edits)) return [];
        return edits.map(
          (e) =>
            new vscode.TextEdit(
              new vscode.Range(
                e.range.start.line,
                e.range.start.character,
                e.range.end.line,
                e.range.end.character
              ),
              e.newText
            )
        );
      },
    }),
    vscode.languages.registerHoverProvider("bhop", {
      async provideHover(document, position) {
        const res = await client.request("textDocument/hover", {
          textDocument: { uri: document.uri.toString() },
          position: { line: position.line, character: position.character },
        });
        if (!res || !res.contents) return null;
        const val =
          typeof res.contents === "string" ? res.contents : res.contents.value;
        return val ? new vscode.Hover(new vscode.MarkdownString(val)) : null;
      },
    }),
    vscode.languages.registerDocumentSymbolProvider("bhop", {
      async provideDocumentSymbols(document) {
        const items = await client.request("textDocument/documentSymbol", {
          textDocument: { uri: document.uri.toString() },
        });
        if (!Array.isArray(items)) return [];
        return items.map((s) => {
          const r = new vscode.Range(
            s.range.start.line, s.range.start.character,
            s.range.end.line, s.range.end.character
          );
          const sr = new vscode.Range(
            s.selectionRange.start.line, s.selectionRange.start.character,
            s.selectionRange.end.line, s.selectionRange.end.character
          );
          return new vscode.DocumentSymbol(s.name, "", s.kind || vscode.SymbolKind.Function, r, sr);
        });
      },
    }),
    vscode.languages.registerDefinitionProvider("bhop", {
      async provideDefinition(document, position) {
        const res = await client.request("textDocument/definition", {
          textDocument: { uri: document.uri.toString() },
          position: { line: position.line, character: position.character },
        });
        if (!res || !res.uri || !res.range) return null;
        return new vscode.Location(
          vscode.Uri.parse(res.uri),
          new vscode.Range(
            res.range.start.line, res.range.start.character,
            res.range.end.line, res.range.end.character
          )
        );
      },
    }),
    vscode.languages.registerCompletionItemProvider(
      "bhop",
      {
        async provideCompletionItems(document, position) {
          const items = await client.request("textDocument/completion", {
            textDocument: { uri: document.uri.toString() },
            position: { line: position.line, character: position.character },
          });
          if (!Array.isArray(items)) return [];
          return items.map((it) => {
            const ci = new vscode.CompletionItem(it.label, it.kind || vscode.CompletionItemKind.Text);
            if (it.detail) ci.detail = it.detail;
            return ci;
          });
        },
      },
      ".",
      '"',
      "/"
    )
  );
}

function deactivate() {}

module.exports = { activate, deactivate };
