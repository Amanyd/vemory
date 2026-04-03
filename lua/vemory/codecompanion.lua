local M = {}

-- Cache references
local _vemory = nil
local _hooked = false

local function get_vemory()
  if not _vemory then
    _vemory = require("vemory")
  end
  return _vemory
end

local function format_context_block(results)
  if not results or #results == 0 then return nil end
  
  local parts = {}
  
  for _, r in ipairs(results) do
    local ext = r.path:match("%.(%w+)$") or "txt"
    local lang_map = {
      lua = "lua", py = "python", js = "javascript", ts = "typescript",
      tsx = "tsx", jsx = "jsx", rs = "rust", go = "go", c = "c", cpp = "cpp",
      h = "c", hpp = "cpp", java = "java", rb = "ruby", sh = "bash",
    }
    local lang = lang_map[ext] or ext
    
    local header = string.format("File: %s (lines %d-%d)", 
      r.path, r.line or 1, r.end_line or r.line or 1)
    
    if r.signature and r.signature ~= "" then
      header = header .. " | " .. r.signature
    end
    
    table.insert(parts, string.format("--- %s ---\n```%s\n%s\n```", header, lang, r.snippet or ""))
  end
  
  return table.concat(parts, "\n\n")
end

---Synchronous search with timeout
---@param query string
---@param limit number
---@param timeout_ms number
---@return table|nil
local function search_sync(query, limit, timeout_ms)
  local vemory = get_vemory()
  local result = nil
  local done = false
  
  vemory.search(query, { limit = limit or 8 }, function(res)
    result = res
    done = true
  end)
  
  vim.wait(timeout_ms or 5000, function() return done end, 20)
  return result
end

---Get codebase context for a query
---@param query string
---@param limit number?
---@return string|nil content, number|nil count
local function get_codebase_context(query, limit)
  local res = search_sync(query, limit or 8, 5000)
  
  if not res or res.status ~= "ok" or not res.results or #res.results == 0 then
    return nil, 0
  end
  
  local content = format_context_block(res.results)
  return content, #res.results
end

---The /codebase slash command implementation
---@class CodeCompanion.SlashCommand.Codebase: CodeCompanion.SlashCommand
local CodebaseSlashCommand = {}

function CodebaseSlashCommand.new(args)
  local self = setmetatable({
    Chat = args.Chat,
    config = args.config,
    context = args.context,
  }, { __index = CodebaseSlashCommand })
  return self
end

---Execute the slash command - prompts for query
---@param SlashCommands CodeCompanion.SlashCommands
function CodebaseSlashCommand:execute(SlashCommands)
  vim.ui.input({ prompt = "Codebase search: " }, function(input)
    if not input or input == "" then
      return
    end
    
    vim.schedule(function()
      vim.notify("[vemory] Searching codebase...", vim.log.levels.INFO)
      self:output(input)
    end)
  end)
end

---Output search results to chat
---@param query string
function CodebaseSlashCommand:output(query)
  local content, count = get_codebase_context(query, 10)
  
  if not content then
    vim.notify("[vemory] No relevant code found", vim.log.levels.WARN)
    return
  end
  
  local config = require("codecompanion.config")
  local full_content = string.format(
    "Here is relevant code from the codebase for: \"%s\"\n\n%s",
    query, content
  )
  
  self.Chat:add_message({
    role = config.constants.USER_ROLE,
    content = full_content,
  }, { visible = true })
  
  vim.notify(string.format("[vemory] Added %d code snippets to chat", count), vim.log.levels.INFO)
end

---Register vemory's slash commands with CodeCompanion
---@param cc_config table CodeCompanion config module
local function register_slash_commands(cc_config)
  if not cc_config or not cc_config.interactions then
    return false
  end
  
  cc_config.interactions.chat = cc_config.interactions.chat or {}
  cc_config.interactions.chat.slash_commands = cc_config.interactions.chat.slash_commands or {}
  
  -- Register /codebase command
  cc_config.interactions.chat.slash_commands["codebase"] = {
    callback = function(args)
      return CodebaseSlashCommand.new(args)
    end,
    description = "Search codebase with vemory semantic search",
    opts = {
      contains_code = true,
    },
  }
  
  return true
end

---Inject automatic codebase context into a chat
---@param chat table The CodeCompanion chat object
---@param query string? Optional specific query, otherwise uses buffer context
local function inject_auto_context(chat, query)
  if not chat or not chat.add_message then
    return
  end
  
  -- Build context query from source buffer or provided query
  local context_query = query
  
  if not context_query then
    -- Get source buffer from chat context (the buffer user had open when starting chat)
    local source_bufnr = nil
    
    -- Try to get source buffer from chat's context
    if chat.context and chat.context.bufnr then
      source_bufnr = chat.context.bufnr
    end
    
    -- Fallback: find most recent non-codecompanion buffer
    if not source_bufnr or not vim.api.nvim_buf_is_valid(source_bufnr) then
      local buffers = vim.api.nvim_list_bufs()
      for i = #buffers, 1, -1 do
        local buf = buffers[i]
        if vim.api.nvim_buf_is_loaded(buf) then
          local ft = vim.bo[buf].filetype
          local bt = vim.bo[buf].buftype
          if ft ~= "codecompanion" and ft ~= "" and bt == "" then
            source_bufnr = buf
            break
          end
        end
      end
    end
    
    if not source_bufnr or not vim.api.nvim_buf_is_valid(source_bufnr) then
      return
    end
    
    local filetype = vim.bo[source_bufnr].filetype
    local filename = vim.api.nvim_buf_get_name(source_bufnr)
    filename = vim.fn.fnamemodify(filename, ":t")
    
    -- Get file content preview (around the cursor or first portion)
    local lines = {}
    local line_count = vim.api.nvim_buf_line_count(source_bufnr)
    local start_line = 1
    local end_line = math.min(line_count, 80)
    
    -- Try to get around cursor position if it's the current buffer
    local current_buf = vim.api.nvim_get_current_buf()
    if current_buf == source_bufnr then
      local ok, cursor = pcall(vim.api.nvim_win_get_cursor, 0)
      if ok then
        start_line = math.max(1, cursor[1] - 30)
        end_line = math.min(line_count, cursor[1] + 30)
      end
    end
    
    local ok, buf_lines = pcall(vim.api.nvim_buf_get_lines, source_bufnr, start_line - 1, end_line, false)
    if ok and buf_lines then
      lines = buf_lines
    end
    
    if #lines > 0 then
      context_query = table.concat(lines, "\n")
    else
      context_query = filetype .. " " .. filename
    end
  end
  
  if not context_query or #context_query < 5 then
    return
  end
  
  -- Search for related code
  local content, count = get_codebase_context(context_query, 6)
  
  if content and count > 0 then
    local config = require("codecompanion.config")
    
    chat:add_message({
      role = config.constants.SYSTEM_ROLE or "system",
      content = string.format(
        [[<codebase_context>
The following code snippets from the user's codebase may be relevant to this conversation:

%s
</codebase_context>]],
        content
      ),
    }, { visible = false }) -- Hidden system message
    
    vim.schedule(function()
      vim.notify(string.format("[vemory] Injected %d code snippets as context", count), vim.log.levels.INFO)
    end)
  end
end

---Hook into CodeCompanion chat creation
local function setup_auto_context_hook()
  if _hooked then return end
  
  -- Hook into chat creation via autocmd
  vim.api.nvim_create_autocmd("User", {
    pattern = "CodeCompanionChatCreated",
    callback = function(args)
      local bufnr = args.data and args.data.bufnr
      if bufnr then
        -- Small delay to let the chat initialize
        vim.defer_fn(function()
          local ok, cc = pcall(require, "codecompanion")
          if ok and cc.buf_get_chat then
            local chat = cc.buf_get_chat(bufnr)
            if chat then
              inject_auto_context(chat)
            end
          end
        end, 200)
      end
    end,
  })
  
  _hooked = true
end

---Check if vemory is properly integrated
---@return table status information
function M.status()
  local vemory = get_vemory()
  local cc_ok, cc_config = pcall(require, "codecompanion.config")
  
  return {
    vemory_available = vemory ~= nil,
    codecompanion_available = cc_ok,
    hooked = _hooked,
    slash_command_registered = cc_ok and cc_config.interactions 
      and cc_config.interactions.chat 
      and cc_config.interactions.chat.slash_commands 
      and cc_config.interactions.chat.slash_commands["codebase"] ~= nil,
  }
end

---Debug command
function M.debug()
  local status = M.status()
  local lines = {
    "[vemory] CodeCompanion Integration Status:",
    "  Vemory available: " .. tostring(status.vemory_available),
    "  CodeCompanion available: " .. tostring(status.codecompanion_available),
    "  Auto-context hooked: " .. tostring(status.hooked),
    "  /codebase registered: " .. tostring(status.slash_command_registered),
  }
  
  -- Test search
  local vemory = get_vemory()
  local search_result = nil
  
  vemory.search("test function", { limit = 1 }, function(res)
    search_result = res
  end)
  
  vim.wait(3000, function() return search_result ~= nil end, 50)
  
  if search_result then
    local works = search_result.status == "ok"
    table.insert(lines, "  Vemory search: " .. (works and "working" or ("error: " .. (search_result.message or "unknown"))))
    if search_result.results then
      table.insert(lines, "  Index has results: " .. tostring(#search_result.results > 0))
    end
  else
    table.insert(lines, "  Vemory search: timeout")
  end
  
  vim.notify(table.concat(lines, "\n"), vim.log.levels.INFO)
end

---Setup the integration
---@param opts table?
function M.setup(opts)
  opts = opts or {}
  
  -- Setup vemory first
  local vemory = get_vemory()
  vemory.setup(opts.vemory or {})
  
  -- Auto-index if requested
  if opts.auto_index then
    vim.defer_fn(function()
      vemory.index(function(res)
        if res.status == "ok" then
          vim.notify("[vemory] " .. (res.message or "indexed"), vim.log.levels.INFO)
        end
      end)
    end, 1000)
  end
  
  -- Register debug command
  if vim.fn.exists(':VemoryDebugCC') ~= 2 then
    vim.api.nvim_create_user_command("VemoryDebugCC", function()
      M.debug()
    end, { desc = "Debug vemory CodeCompanion integration" })
  end
  
  -- Setup auto-context injection
  if opts.auto_context ~= false then
    setup_auto_context_hook()
  end
  
  -- Register slash commands when CodeCompanion config is available
  local function try_register()
    local ok, cc_config = pcall(require, "codecompanion.config")
    if ok then
      register_slash_commands(cc_config)
      return true
    end
    return false
  end
  
  -- Try immediately
  if not try_register() then
    -- Try after a delay
    vim.defer_fn(function()
      if not try_register() then
        -- Try on CodeCompanion event
        vim.api.nvim_create_autocmd("User", {
          pattern = "CodeCompanionStarted",
          once = true,
          callback = function()
            try_register()
          end,
        })
      end
    end, 500)
  end
end

---Manual context injection for current chat
---@param query string?
function M.inject_context(query)
  -- Find the current CodeCompanion chat
  local ok, cc = pcall(require, "codecompanion")
  if not ok then
    vim.notify("[vemory] CodeCompanion not available", vim.log.levels.ERROR)
    return
  end
  
  local chat = cc.last_chat and cc.last_chat()
  if not chat then
    vim.notify("[vemory] No active chat found", vim.log.levels.WARN)
    return
  end
  
  if query then
    local content, count = get_codebase_context(query, 10)
    if content then
      local config = require("codecompanion.config")
      chat:add_message({
        role = config.constants.USER_ROLE,
        content = "Here is relevant code from the codebase:\n\n" .. content,
      }, { visible = true })
      vim.notify(string.format("[vemory] Added %d code snippets", count), vim.log.levels.INFO)
    else
      vim.notify("[vemory] No relevant code found", vim.log.levels.WARN)
    end
  else
    vim.ui.input({ prompt = "Search codebase: " }, function(input)
      if input and input ~= "" then
        M.inject_context(input)
      end
    end)
  end
end

---Extension entry point for CodeCompanion
---@type CodeCompanion.Extension
M.extension = {
  ---@param opts table
  setup = function(opts)
    opts = opts or {}
    
    local vemory = get_vemory()
    vemory.setup(opts.vemory or {})
    
    -- Auto-index if requested
    if opts.auto_index then
      vim.defer_fn(function()
        vemory.index(function(res)
          if res.status == "ok" then
            vim.notify("[vemory] " .. (res.message or "indexed"), vim.log.levels.INFO)
          end
        end)
      end, 1000)
    end
    
    -- When used as extension, config is guaranteed to be available
    local ok, cc_config = pcall(require, "codecompanion.config")
    if ok then
      register_slash_commands(cc_config)
    end
    
    -- Setup auto-context
    if opts.auto_context ~= false then
      setup_auto_context_hook()
    end
  end,
  
  exports = {
    search = function(query, opts, callback)
      return get_vemory().search(query, opts, callback)
    end,
    index = function(callback)
      return get_vemory().index(callback)
    end,
    inject_context = M.inject_context,
  },
}

return M
