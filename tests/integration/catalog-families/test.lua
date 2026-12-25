-- catalog.families: every registered model once, in a named family, so the
-- New Machine dialog's Model menu has a heading for it.
local fams = catalog.families
local seen = {}
local count = 0
for _, f in ipairs(fams) do
    assert(f.label ~= "Other", "models in no family: " .. table.concat(f.models, ", "))
    assert(#f.models > 0, "empty family " .. f.label)
    for _, m in ipairs(f.models) do
        assert(not seen[m], "model listed twice: " .. m)
        seen[m] = f.label
        count = count + 1
    end
end
for _, m in ipairs(catalog.models) do
    assert(seen[m], "registered model in no family: " .. m)
end
assert(count == #catalog.models, "families list a model that is not registered")
-- The order the menu shows: compact Macs first, the Lisa last.
assert(fams[1].label == "Compact Macs", "first family: " .. fams[1].label)
assert(fams[#fams].label == "Lisa", "last family: " .. fams[#fams].label)
assert(fams[1].models[1] == "mac128k", "oldest compact first")
echo(F"catalog-families: ${#fams} families, ${count} models")
quit()
