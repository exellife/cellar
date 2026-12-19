-- authorize() table-level read gate for authz_read_paths_test.py (review 2026-12 #7):
-- viewers may not list categories / items / notes. Every read path — direct list,
-- embed, /sync/pull, realtime subscribe — must honour it.
local hidden = { categories = true, items = true, notes = true }
function authorize(op, table, row, who)
  if op == 'list' and hidden[table] and who.role == 'viewer' then return false end
  return true
end
