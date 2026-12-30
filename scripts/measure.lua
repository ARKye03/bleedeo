-- Measures plain mpv like bench.blood measures Bleedeo, and writes the same numbers to the file named
-- by the script option measure-to.
local full = mp.get_opt("measure-full") == "yes"
local fullscreen = mp.get_opt("measure-fullscreen") == "yes"
local PLAY, JUMPS, REST = full and 600 or 15, 20, 10

local n = {player = "mpv", fullscreen = fullscreen, jumps_ms = {}, jumps_lost = 0, others_cpu = 0}

local function number(name) return mp.get_property_number(name, 0) end

local function read(path)
    local file = assert(io.open(path))
    local text = file:read("*a")
    file:close()
    return text
end

local function sample()
    local ticks, column = 0, 0
    for word in read("/proc/stat"):match("^cpu ([^\n]*)"):gmatch("%d+") do
        column = column + 1
        -- Idle and waiting for a disk; from the ninth on, the time was already counted.
        if column ~= 4 and column ~= 5 and column < 9 then ticks = ticks + tonumber(word) end
    end
    return {
        at = mp.get_time(), own = os.clock(), busy = ticks / 100,
        drops = number("frame-drop-count"), decoder_drops = number("decoder-frame-drop-count"),
    }
end

local function add_cpu(a, b)
    local own, time = b.own - a.own, b.at - a.at
    n.others_cpu = math.max(n.others_cpu, 100 * (b.busy - a.busy - own) / time)
    return 100 * own / time
end

local function stop(why)
    io.stderr:write("mpv: " .. why .. "\n")
    mp.commandv("quit", "1")
end

local sent, restarted
mp.register_event("playback-restart", function()
    if sent and not restarted then restarted = mp.get_time() end
end)

local function rest()
    mp.set_property_bool("pause", true)
    mp.add_timeout(2, function()
        local mark = sample()
        mp.add_timeout(REST, function()
            n.paused_cpu = add_cpu(mark, sample())
            n.memory_mib = math.floor(tonumber(read("/proc/self/status"):match("VmHWM:%s*(%d+)")) / 1024)
            local file = assert(io.open(mp.get_opt("measure-to"), "w"))
            file:write(require("mp.utils").format_json(n), "\n")
            file:close()
            mp.commandv("quit")
        end)
    end)
end

local function jump(i, mark)
    if i > JUMPS then
        add_cpu(mark, sample())
        return rest()
    end
    local by = number("time-pos") < 300 and 600 or -600
    sent, restarted = mp.get_time(), nil
    mp.command_native_async({"seek", tostring(by), "relative+keyframes"}, function() end)
    mp.add_timeout(1, function()
        if not restarted then n.jumps_lost = n.jumps_lost + 1 end
        table.insert(n.jumps_ms, restarted and (restarted - sent) * 1000 or 1000)
        jump(i + 1, mark)
    end)
end

local function play()
    local w, h = number("osd-width"), number("osd-height")
    local screen_w, screen_h = number("display-width"), number("display-height")
    if number("duration") < 660 then return stop("measuring needs a video of at least 11 minutes") end
    if fullscreen and (w ~= screen_w or h ~= screen_h) then
        return stop(string.format("fullscreen not granted: the window is %dx%d on a %dx%d screen", w, h, screen_w, screen_h))
    end
    local a = sample()
    mp.add_timeout(PLAY, function()
        local b = sample()
        n.playing_cpu = add_cpu(a, b)
        n.play_s = b.at - a.at
        n.fps = number("container-fps")
        n.width, n.height = number("osd-width"), number("osd-height")
        n.decoder = mp.get_property("hwdec-current", "")
        n.drops, n.decoder_drops = b.drops - a.drops, b.decoder_drops - a.decoder_drops
        jump(1, b)
    end)
end

local started = false
mp.register_event("file-loaded", function()
    if not started then
        -- Some compositors ignore a request made before the window is there.
        if fullscreen then mp.add_timeout(0.5, function() mp.set_property_bool("fullscreen", true) end) end
        mp.add_timeout(2, play)
    end
    started = true
end)
mp.register_event("end-file", function(event)
    if event.reason == "error" then stop("cannot play the file") end
end)
