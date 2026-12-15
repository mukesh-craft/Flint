-- Flint language-server setup for Neovim's built-in LSP client.
--
--   require("flint").setup()
--
-- Optional overrides:
--   require("flint").setup({ cmd = { "/path/to/flint-lsp", "--flintc", "/path/to/flintc" } })

local M = {}

function M.setup(opts)
  opts = opts or {}
  local cmd = opts.cmd or {
    vim.env.FLINT_LSP or "flint-lsp",
    "--flintc",
    vim.env.FLINT_FLINTC or "flintc",
  }

  vim.api.nvim_create_autocmd("FileType", {
    group = vim.api.nvim_create_augroup("flint_lsp", { clear = true }),
    pattern = "flint",
    callback = function(args)
      local name = vim.api.nvim_buf_get_name(args.buf)
      local start = name ~= "" and vim.fn.fnamemodify(name, ":p:h") or vim.fn.getcwd()
      local root = vim.fn.getcwd()
      local manifest = vim.fn.findfile("flint.toml", start .. ";")
      if manifest ~= "" then
        root = vim.fn.fnamemodify(manifest, ":p:h")
      else
        local git = vim.fn.finddir(".git", start .. ";")
        if git ~= "" then
          root = vim.fn.fnamemodify(git, ":p:h")
        end
      end
      vim.lsp.start({ name = "flint-lsp", cmd = cmd, root_dir = root }, { bufnr = args.buf })
    end,
  })
end

return M
