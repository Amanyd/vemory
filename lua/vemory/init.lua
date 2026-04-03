local M = {}

local state = {
  job_id = nil,
  pending = {},
  ready = false,
  binary = nil,
  root = nil,
  models = nil,
}

-- Fast table-based buffer to avoid string concat lag
local buffer_table = {}

local function get_binary_path()
  if state.binary then return state.binary end
  local script_path = debug.getinfo(1, "S").source:sub(2)
  local plugin_root = vim.fn.fnamemodify(script_path, ":h:h:h")
  
  -- Check common build locations
  local candidates = {
    plugin_root .. "/build/vemory",
    plugin_root .. "/vemory",
    vim.fn.exepath("vemory"),
  }
  
  for _, p in ipairs(candidates) do
    if vim.fn.executable(p) == 1 then
      state.binary = p
      return p
    end
  end
  return nil
end

local function get_models_path()
  if state.models then return state.models end
  local script_path = debug.getinfo(1, "S").source:sub(2)
  local plugin_root = vim.fn.fnamemodify(script_path, ":h:h:h")
  
  local candidates = {
    plugin_root .. "/build/models",
    plugin_root .. "/models",
  }
  
  for _, p in ipairs(candidates) do
    if vim.uv.fs_stat(p .. "/all-MiniLM-L6-v2.onnx") then
      state.models = p
      return p
    end
  end
  return plugin_root .. "/build/models"
end

local function process_line(line)
  if line == "" then return end
  local ok, data = pcall(vim.json.decode, line)
  if not ok then return end

  if data.status == "ok" and data.message == "ready" then
    state.ready = true
    return
  end

  if data.status == "progress" then
    vim.schedule(function()
      vim.notify(string.format("[vemory] %s: %d/%d", data.phase, data.current, data.total), vim.log.levels.INFO)
    end)
    return
  end

  -- Resolve the oldest pending callback
  local cb = table.remove(state.pending, 1)
  if cb then
    vim.schedule(function() cb(data) end)
  end
end

local function on_stdout(_, data, _)
  if not data then return end
  
  -- jobstart splits by newlines, each element is a line
  -- Last element is usually empty string or partial line
  for i, line in ipairs(data) do
    if i < #data then
      -- Complete line
      if buffer_table[1] then
        line = table.concat(buffer_table) .. line
        buffer_table = {}
      end
      process_line(line)
    else
      -- Last element: partial (save for next callback)
      if line ~= "" then
        table.insert(buffer_table, line)
      end
    end
  end
end

local function on_exit(_, code, _)
  state.job_id = nil
  state.ready = false
  state.pending = {}
  buffer_table = {}
  if code ~= 0 then
    vim.schedule(function()
      vim.notify("[vemory] daemon exited with code " .. code, vim.log.levels.WARN)
    end)
  end
end

function M.start(opts)
  opts = opts or {}
  if state.job_id then return true end

  local bin = opts.binary or get_binary_path()
  if not bin then
    vim.notify("[vemory] binary not found. Run 'make build'", vim.log.levels.ERROR)
    return false
  end

  local root = opts.root or vim.fn.getcwd()
  local models = opts.models or get_models_path()

  state.root = root
  state.ready = false
  buffer_table = {}

  state.job_id = vim.fn.jobstart({
    bin,
    "--root", root,
    "--models", models,
  }, {
    on_stdout = on_stdout,
    on_stderr = function(_, data) end,
    on_exit = on_exit,
    stdout_buffered = false, -- Streaming mode
  })

  return state.job_id > 0
end

local function send_when_ready(msg, callback)
  if callback then
    table.insert(state.pending, callback)
  end
  
  if state.ready then
    vim.fn.chansend(state.job_id, vim.json.encode(msg) .. "\n")
    return
  end
  
  -- Poll for ready state
  local timer = vim.uv.new_timer()
  local attempts = 0
  timer:start(50, 50, function()
    attempts = attempts + 1
    if state.ready then
      timer:stop()
      timer:close()
      vim.schedule(function()
        vim.fn.chansend(state.job_id, vim.json.encode(msg) .. "\n")
      end)
    elseif attempts > 100 or not state.job_id then
      timer:stop()
      timer:close()
      -- Remove the callback we added since we're timing out
      if callback then
        for i, cb in ipairs(state.pending) do
          if cb == callback then
            table.remove(state.pending, i)
            break
          end
        end
        vim.schedule(function()
          callback({ status = "error", message = "timeout" })
        end)
      end
    end
  end)
end

function M.stop()
  if not state.job_id then return end
  -- Try graceful exit first
  vim.fn.chansend(state.job_id, vim.json.encode({ command = "exit" }) .. "\n")
  vim.defer_fn(function()
    if state.job_id then vim.fn.jobstop(state.job_id) end
  end, 200)
end

function M.index(callback)
  if not M.start() then
    if callback then callback({ status = "error", message = "no_binary" }) end
    return
  end
  send_when_ready({ command = "index" }, callback)
end

function M.search(query, opts, callback)
  opts = opts or {}
  local limit = opts.limit or 8
  
  if not M.start() then
    if callback then callback({ status = "error", message = "no_binary" }) end
    return
  end

  send_when_ready({ command = "search", query = query, limit = limit }, callback)
end

function M.stats(callback)
  if not M.start() then
    if callback then callback({ status = "error", message = "no_binary" }) end
    return
  end
  send_when_ready({ command = "stats" }, callback)
end

function M.setup(opts)
  opts = opts or {}
  if opts.binary then state.binary = opts.binary end
  if opts.models then state.models = opts.models end
  if opts.auto_start then M.start() end
end

return M