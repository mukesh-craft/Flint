// Flint VS Code extension: launches the Rust language server.
//
// The server is a separate process speaking LSP over stdio. This file is the
// whole client — no TypeScript build step, no bundler — because the extension
// must load fast on a phone-hosted remote, where every millisecond of toolchain
// is real cost.

const fs = require("fs");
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

  client = new LanguageClient("flintLsp", "flint-lsp", serverOptions, clientOptions);
  context.subscriptions.push(client);
  return client.start();
}

function deactivate() {
  return client ? client.stop() : undefined;
}

module.exports = { activate: start, deactivate };