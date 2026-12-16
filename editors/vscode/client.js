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
  return fs.existsSync(bundled) ? bundled : "flint-lsp";
}

let flintTerminal;

function shellQuote(s) {
  return "'" + String(s).replace(/'/g, "'\\''") + "'";
}

function resolveFlintcPath() {
  const configured = vscode.workspace.getConfiguration("flint.run").get("flintcPath", "");
  if (configured) {
    return expandWorkspace(configured);
  }
  const folders = vscode.workspace.workspaceFolders;
  if (folders && folders.length > 0) {
    const candidate = path.join(folders[0].uri.fsPath, "flintc");
    if (fs.existsSync(candidate)) {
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
  if (fs.existsSync(driver)) {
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
function start(context) {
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

  const clientOptions = {
    documentSelector: [{ scheme: "file", language: "flint" }],
    synchronize: {
      fileEvents: vscode.workspace.createFileSystemWatcher("**/*.fl"),
    },
    outputChannel: vscode.window.createOutputChannel("Flint Language Server"),
  };

  context.subscriptions.push(
    vscode.commands.registerCommand("flint.runCurrentFile", (uri) => runFlintFile(context, uri))
  );
  client = new LanguageClient("flintLsp", "flint-lsp", serverOptions, clientOptions);
  context.subscriptions.push(client);
  return client.start();
}

function deactivate() {
  return client ? client.stop() : undefined;
}

module.exports = { activate: start, deactivate };