-- Bulk-import rpc for rt_bulk_test.py (LuaJIT re-entry regression). Walks a large
-- args array (lazy FFI proxies, hot enough to compile a trace) and, per item,
-- INSERTs a note and cellar.rt_emit()s it while a subscriber is live — the shape
-- of carparts' import_products that segfaulted the whole process.
local function esc(s) return (tostring(s):gsub('\\', '\\\\'):gsub('"', '\\"')) end

function on_realtime(change, subscriber)
  local row = change.row
  if row and row.title and tostring(row.title):match('^SILENT') then return false end
  return true
end

function rpc(name, args, who)
  if name == 'bulk' then
    local items, n, i = args.items, 0, 1
    while items[i] ~= nil do
      local it = items[i]
      local codes, c, tags = it.codes, 1, {}
      while codes[c] ~= nil do tags[#tags + 1] = codes[c]; c = c + 1 end
      local title = tostring(it.title)
      local body = table.concat(tags, ',')
      cellar.exec('INSERT INTO notes (title, body) VALUES (?1, ?2)', { title, body })
      local row = cellar.query('SELECT id, title, body FROM notes WHERE rowid = last_insert_rowid()')[1]
      cellar.rt_emit('notes', 'INSERT', '{"id":"' .. esc(row.id) .. '","title":"' .. esc(row.title)
        .. '","body":"' .. esc(row.body) .. '"}')
      n = n + 1; i = i + 1
    end
    return { imported = n, len = cellar.len and cellar.len(items) or -1 }
  end
  return nil, 'unknown rpc ' .. tostring(name)
end
