-- plugin/vemory.lua
-- Auto-loaded by Neovim on startup to register commands

if vim.g.loaded_vemory then
  return
end
vim.g.loaded_vemory = true

-- Register commands directly here to guarantee they exist on startup
local function register_commands()
  vim.api.nvim_create_user_command("VemoryIndex", function()
    local vemory = require("vemory")
    vemory.index(function(res)
      if res.status == "ok" then
        vim.notify("[vemory] " .. res.message, vim.log.levels.INFO)
      else
        vim.notify("[vemory] " .. (res.message or "error"), vim.log.levels.ERROR)
      end
    end)
  end, { desc = "Index codebase with vemory" })

  vim.api.nvim_create_user_command("VemoryStats", function()
    local vemory = require("vemory")
    vemory.stats(function(res)
      if res.status == "ok" then
        vim.notify(string.format("[vemory] %d files, %d chunks indexed", res.files or 0, res.chunks or 0), vim.log.levels.INFO)
      else
        vim.notify("[vemory] " .. (res.message or "error"), vim.log.levels.ERROR)
      end
    end)
  end, { desc = "Show vemory index stats" })

  vim.api.nvim_create_user_command("VemorySearch", function(cmd)
    local vemory = require("vemory")
    local query = cmd.args
    
    local function show_results(res)
      if not res.results or #res.results == 0 then
        vim.notify("[vemory] No results found", vim.log.levels.WARN)
        return
      end
      
      local qf_items = {}
      for _, r in ipairs(res.results) do
        table.insert(qf_items, {
          filename = r.path,
          lnum = r.line or 1,
          col = 1,
          text = string.format("[%.3f] %s", r.score or 0, r.signature or r.snippet:sub(1, 60):gsub("\n", " ")),
        })
      end
      
      vim.fn.setqflist(qf_items, "r")
      vim.fn.setqflist({}, "a", { title = "Vemory: " .. query })
      vim.cmd("copen")
      vim.notify(string.format("[vemory] Found %d results", #res.results), vim.log.levels.INFO)
    end
    
    if query == "" then
      vim.ui.input({ prompt = "Search: " }, function(input)
        if input and input ~= "" then
          query = input
          vemory.search(input, { limit = 20 }, show_results)
        end
      end)
    else
      vemory.search(query, { limit = 20 }, show_results)
    end
  end, { nargs = "*", desc = "Search codebase with vemory" })

  vim.api.nvim_create_user_command("VemoryStop", function()
    local vemory = require("vemory")
    vemory.stop()
    vim.notify("[vemory] Stopped daemon", vim.log.levels.INFO)
  end, { desc = "Stop vemory daemon" })
end

register_commands()

-- Ensure daemon stops on vim exit
vim.api.nvim_create_autocmd("VimLeavePre", {
  callback = function()
    local ok, vemory = pcall(require, "vemory")
    if ok then
      vemory.stop()
    end
  end,
  once = true,
})
