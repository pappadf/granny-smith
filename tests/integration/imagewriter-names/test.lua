-- See config.mk.
machine.boot{model = "plus", rom = vars.ROM, config = "{\"options\":{\"imagewriter\":\"imagewriter2\"}}"}

for _, p in ipairs({machine.printer, machine.appletalk.printer}) do
    -- The driver's status query: a job, but nothing printed yet
    p.feed("\x1b?")
    assert(p.busy, "the query did not start a job")
    assert(p.status == "status: idle", F"a query reads as '${p.status}', not idle")
    -- Text on the page: printing
    p.feed("Page one\x0d\x0a")
    assert(p.status:find("^status: printing") ~= nil, F"a job printing reads as '${p.status}'")
    p.feed("\x0c")
    p.eject()
    assert(p.jobs == 1, "the job did not become a document")
    assert(p.status == "status: idle", "the printer is not idle after the job")
end

-- Two first documents, two names
assert(files.path_exists(F"${vars.PRINT_DIR}/imagewriter2-00001-Print.pdf"),
    "the serial ImageWriter's document is not imagewriter2-00001-Print.pdf")
assert(files.path_exists(F"${vars.PRINT_DIR}/appletalk-imagewriter-00001-Print.pdf"),
    "the AppleTalk ImageWriter's document is not appletalk-imagewriter-00001-Print.pdf")

echo("PASS: imagewriter-names")
quit()
