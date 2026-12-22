-- Single-threaded HAProxy. A stream picks its destination exactly once.
local route = Map.new("route.map", Map._str)
core.register_action("dcn-route", {"http-req"}, function(txn)
    -- Allow slow PT restoration up to the application startup window plus drain time.
    for i = 1, 3001 do
        local state = route:lookup("route")
        if state == "open" then
            txn:set_var("txn.destination", txn:get_var("txn.safe") and "reads" or "writer")
            return
        end
        if txn:get_var("txn.safe") and (state == "freeze" or state == "reader") then
            txn:set_var("txn.destination", state == "freeze" and "reads" or "standby")
            return
        end
        -- Never dispatch a write twice, even if a response was lost.
        if i < 3001 then core.msleep(50) end
    end
end)
