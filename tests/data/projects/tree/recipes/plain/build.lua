function build(slice, options, deps)
    otok.cmake{}
    local libs = otok.glob("lib/*plain*", slice.prefix)  -- libplain.a, or plain.lib with MSVC
    assert(#libs == 1, "expected one library, found " .. #libs)
    return { libraries = { plain = libs[1] }, headers = slice.prefix .. "/include" }
end
