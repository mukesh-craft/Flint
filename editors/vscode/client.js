// Flint VS Code extension: launches the Rust language server.
//
// The server is a separate process speaking LSP over stdio. This file is the
// whole client — no TypeScript build step, no bundler — because the extension
// must load fast on a phone-hosted remote, where every millisecond of toolchain
// is real cost.

const fs = require("fs");
const path = require("path");
const vscode = require("vscode");
const { LanguageClient, TransportKind } = require("vscode-languageclient/node");

let client;
let clientRunning = false;

// Workspace Trust: the extension declares "limited" untrusted-workspace
// support, so it activates (and contributes the Flint grammar) even in
// Restricted Mode -- without this, VS Code disables the extension wholesale
// and .fl files silently fall back to Plain Text. Everything that spawns
// a process (flint-lsp, flintc, notebook cells) stays paused until the
// user trusts the folder; highlighting never needs trust.
function isTrusted() {
  return vscode.workspace.isTrusted !== false;
}

function warnUntrusted(what) {
  vscode.window.showWarningMessage(
    "Flint: " + what + " needs a trusted folder. The language server is paused in Restricted Mode -- click Trust in the banner above to enable it. Syntax highlighting still works."
  );
}

function expandWorkspace(value) {
  // VS Code does not substitute ${workspaceFolder} in arbitrary settings,
  // so workspace-relative server/compiler paths are expanded here.
  if (typeof value !== "string") return value;
  const folders = vscode.workspace.workspaceFolders;
  if (folders && folders.length > 0) {
    return value.replaceAll("${workspaceFolder}", folders[0].uri.fsPath);
  }
  return value;
}

function serverCommand(context) {
  const config = vscode.workspace.getConfiguration("flint.lsp");
  const configured = config.get("serverPath", "");
  // An explicit setting (absolute or ${workspaceFolder}-relative) always wins.
  if (configured) {
    return expandWorkspace(configured);
  }
  // Otherwise the server bundled in bin/ wins over PATH, so a packaged
  // extension works with zero configuration on any machine.
  const bundled = `${context.extensionPath}/bin/flint-lsp`;
  // existsSync alone is not enough: a packaged binary that lost its
  // executable bit (or is a placeholder file) fails to spawn with a
  // cryptic "couldn't create connection to server". Prefer an actually
  // executable bundled server, else fall back to PATH ("anywhere" runs).
  return isExecutableFile(bundled) ? bundled : "flint-lsp";
}

let flintTerminal;

function shellQuote(s) {
  return "'" + String(s).replace(/'/g, "'\\''") + "'";
}

function isExecutableFile(p) {
  try {
    fs.accessSync(p, fs.constants.X_OK);
    return fs.statSync(p).isFile();
  } catch (_) {
    return false;
  }
}

function resolveFlintcPath() {
  const configured = vscode.workspace.getConfiguration("flint.run").get("flintcPath", "");
  if (configured) {
    return expandWorkspace(configured);
  }
  const folders = vscode.workspace.workspaceFolders;
  if (folders && folders.length > 0) {
    const candidate = path.join(folders[0].uri.fsPath, "flintc");
    if (isExecutableFile(candidate)) {
      return candidate;
    }
  }
  return "flintc";
}

// Run the current .fl file in the integrated terminal, like a play button
// in other editors. The workspace driver (`flint run`) is preferred — it
// owns the cache and .flint/bin layout — otherwise flintc AOT-builds to
// .flint/bin/<name> and runs the artifact (-o builds and runs). POSIX
// shell syntax: terminals on Linux/macOS/Termux.
function runFlintFile(context, uriArg) {
  if (!isTrusted()) {
    warnUntrusted("Running a Flint file");
    return;
  }
  let target = null;
  if (typeof uriArg === "string" && uriArg) {
    target = vscode.Uri.parse(uriArg);
  } else if (uriArg && uriArg.fsPath) {
    target = uriArg;
  } else if (uriArg && uriArg.uri) {
    target = uriArg.uri;
  }
  const editor = vscode.window.activeTextEditor;
  if (!target && editor && editor.document.languageId === "flint") {
    target = editor.document.uri;
  }
  if (!target || target.scheme !== "file") {
    vscode.window.showErrorMessage("Flint: open a .fl file to run it.");
    return;
  }
  const file = target.fsPath;
  const wsFolder = vscode.workspace.getWorkspaceFolder(target)?.uri.fsPath
    || vscode.workspace.workspaceFolders?.[0]?.uri.fsPath
    || path.dirname(file);
  const driver = path.join(wsFolder, "flint");
  let cmd;
  // existsSync is not enough: <workspace>/flint can be a directory (for
  // example a workspace opened on a parent folder, where a case-insensitive
  // filesystem resolves "flint" to the Flint/ repo directory). Executing a
  // directory fails with "permission denied", so require a real executable.
  if (isExecutableFile(driver)) {
    cmd = `${shellQuote(driver)} run ${shellQuote(file)}`;
  } else {
    const base = path.basename(file).replace(/\.fl$/, "");
    const binDir = path.join(wsFolder, ".flint", "bin");
    const out = path.join(binDir, base);
    cmd = `mkdir -p ${shellQuote(binDir)} && ${shellQuote(resolveFlintcPath())} ${shellQuote(file)} -o ${shellQuote(out)}`;
  }
  if (!flintTerminal || (flintTerminal.exitStatus && flintTerminal.exitStatus.reason === 0)) {
    flintTerminal = vscode.window.createTerminal({ name: "Flint", cwd: wsFolder });
  }
  flintTerminal.show();
  flintTerminal.sendText(cmd);
}
function startKernel(context) {
  try {
    const { execFile } = require("child_process");
    const os = require("os");
    const controller = vscode.notebooks.createNotebookController(
      "flint-kernel",
      "flint-notebook",
      "Flint",
      async (cells) => {
        for (const cell of cells) {
          const execution = controller.createNotebookCellExecution(cell);
          execution.start(Date.now());
          if (!isTrusted()) {
            const trustMsg = "Flint: notebook execution needs a trusted folder (Restricted Mode is on). Click Trust in the banner above, then run the cell again.";
            await execution.replaceOutput([
              new vscode.NotebookCellOutput([
                vscode.NotebookCellOutputItem.text(trustMsg),
                vscode.NotebookCellOutputItem.error({ name: "FlintError", message: trustMsg }),
              ]),
            ]);
            execution.end(false);
            continue;
          }
          const dir = fs.mkdtempSync(path.join(os.tmpdir(), "flint-nb-"));
          const src = path.join(dir, "cell.fl");
          const bin = path.join(dir, "cell");
          const run = (file, args) =>
            new Promise((resolve, reject) =>
              execFile(file, args, { timeout: 30000, maxBuffer: 10 * 1024 * 1024 }, (err, stdout, stderr) =>
                err ? reject(Object.assign(err, { stdout, stderr })) : resolve({ stdout, stderr })
              )
            );
          try {
            fs.writeFileSync(src, cell.document.getText());
            await run(resolveFlintcPath(), [src, "-o", bin, "--no-run"]);
            const out = await run(bin, []);
            await execution.replaceOutput([
              new vscode.NotebookCellOutput([
                vscode.NotebookCellOutputItem.text(out.stdout || "(no output)"),
              ]),
            ]);
            execution.end(true);
          } catch (e) {
            const msg = String((e && (e.stderr || e.stdout)) || (e && e.message) || e);
            await execution.replaceOutput([
              new vscode.NotebookCellOutput([
                vscode.NotebookCellOutputItem.text(msg),
                vscode.NotebookCellOutputItem.error({ name: "FlintError", message: msg }),
              ]),
            ]);
            execution.end(false);
          } finally {
            try { fs.rmSync(dir, { recursive: true, force: true }); } catch (_) {}
          }
        }
      }
    );
    controller.supportedLanguages = ["flint"];
    controller.description = "Run Flint cells with the installed flintc";
    context.subscriptions.push(controller);
  } catch (_) {
    // The notebook kernel is optional; language features do not depend on it.
  }
}

let outputChannel;

function ensureClient(context) {
  if (client) return client;
  const config = vscode.workspace.getConfiguration("flint.lsp");
  const args = (config.get("arguments", ["--flintc", "flintc"]) || []).map(expandWorkspace);
  // stdio transport: the server owns stdout, so nothing here may print to it.
  const serverOptions = {
    run: { command: serverCommand(context), args, transport: TransportKind.stdio },
    debug: {
      command: serverCommand(context),
      args,
      transport: TransportKind.stdio,
      options: { cwd: context.extensionPath },
    },
  };
  if (!outputChannel) {
    outputChannel = vscode.window.createOutputChannel("Flint Language Server");
  }
  const clientOptions = {
    documentSelector: [{ scheme: "file", language: "flint" }],
    synchronize: {
      configurationSection: "flint",
      fileEvents: vscode.workspace.createFileSystemWatcher("**/*.fl"),
    },
    outputChannel,
  };
  client = new LanguageClient("flintLsp", "flint-lsp", serverOptions, clientOptions);
  context.subscriptions.push(client);
  return client;
}

async function startClient(context) {
  if (!isTrusted()) {
    warnUntrusted("Starting flint-lsp");
    return;
  }
  if (clientRunning) return;
  const c = ensureClient(context);
  try {
    await c.start();
    clientRunning = true;
  } catch (e) {
    clientRunning = false;
    // Drop the half-initialized client so Restart builds a clean one.
    try { c.dispose(); } catch (_) {}
    if (client === c) client = undefined;
    vscode.window.showErrorMessage(
      "Flint language server failed to start: " + (e && e.message ? e.message : e) + ". Run Flint: Restart Language Server after fixing the server path."
    );
  }
}

function start(context) {

  context.subscriptions.push(
    vscode.commands.registerCommand("flint.runCurrentFile", (uri) => runFlintFile(context, uri))
  );
  context.subscriptions.push(
    vscode.commands.registerCommand("flint.restartLanguageServer", async () => {
      if (!isTrusted()) {
        warnUntrusted("Restarting the language server");
        return;
      }
      try {
        if (client) {
          try { await client.stop(); } catch (_) {}
          try { client.dispose(); } catch (_) {}
          client = undefined;
          clientRunning = false;
        }
        await startClient(context);
        if (clientRunning) {
          vscode.window.showInformationMessage("Flint: language server restarted");
        }
      } catch (e) {
        vscode.window.showErrorMessage("Flint: language server restart failed: " + (e && e.message ? e.message : e));
      }
    })
  );
  context.subscriptions.push(
    vscode.commands.registerCommand("flint.exportLsif", async () => {
      const picked = await vscode.window.showSaveDialog({
        defaultUri: vscode.workspace.workspaceFolders?.[0]?.uri,
        saveLabel: "Export LSIF index",
        filters: { "LSIF": ["lsif"] },
      });
      if (!picked) return;
      if (!client || !clientRunning) {
        vscode.window.showErrorMessage("Flint: language server is not running. Trust this folder or run Flint: Restart Language Server first.");
        return;
      }
      try {
        await client.sendRequest("workspace/executeCommand", {
          command: "flint.exportLsifToFile",
          arguments: [picked.fsPath],
        });
        vscode.window.showInformationMessage(`Flint: LSIF index written to ${picked.fsPath}`);
      } catch (e) {
        vscode.window.showErrorMessage(`Flint: LSIF export failed: ${e && e.message ? e.message : e}`);
      }
    })
  );
  startKernel(context);
  if (typeof vscode.workspace.onDidGrantWorkspaceTrust === "function") {
    context.subscriptions.push(
      vscode.workspace.onDidGrantWorkspaceTrust(() => { void startClient(context); })
    );
  }
  // A failed (or trust-paused) start must not fail activation itself:
  // rejecting here made VS Code report "Activating extension failed" and
  // dropped every command registered above. startClient resolves either way.
  return startClient(context);
}

function deactivate() {
  if (!client || !clientRunning) return undefined;
  clientRunning = false;
  try {
    return client.stop();
  } catch (_) {
    return undefined;
  }
}

module.exports = { activate: start, deactivate };