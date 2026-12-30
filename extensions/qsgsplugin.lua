local raw_toast = package.loadlib("./qsgsplugin.dll", "show_hello_toast")
local raw_play = package.loadlib("./qsgsplugin.dll", "play_emotion")
local raw_audio = package.loadlib("./qsgsplugin.dll", "play_audio")
local raw_change_bgm = package.loadlib("./qsgsplugin.dll", "change_bgm")
local raw_change_bg = package.loadlib("./qsgsplugin.dll", "change_bg")

local function getTempFilePath(filename)
    local tmp = os.getenv("TEMP") or os.getenv("TMP") or "."
    tmp = tmp:gsub("[/\\]+$", "")
    return tmp .. "\\" .. filename
end

local function writeAndInvoke(raw_fn, filename, payload)
    if not raw_fn then return end
    local f = io.open(getTempFilePath(filename), "wb")
    if f then
        f:write(payload)
        f:close()
    end
    raw_fn()
end

local function toHex(str)
    return (str:gsub(".", function(c)
        return string.format("%02X", string.byte(c))
    end))
end

-- 右上角绿色半透明日志框（支持 UTF-8 及换行）
-- 单机/本机：ToastLog("Hello World\n高达杀 V2 已加载！")
-- 联机全员：ToastLog("Hello World\n高达杀 V2 已加载！", room)
local function ToastLog(text, room)
    local msg = tostring(text or "Hello World")
    if room ~= nil then
        room:doBroadcastNotify(sgs.CommandType.S_COMMAND_UNKNOWN, sgs.QVariant("__TOAST__:" .. toHex(msg)))
        return
    end
    writeAndInvoke(raw_toast, "qsgs_toast.utf8", msg)
end

-- 左下角帧动画（emotion 如 "seshia" / "CORE_EARTHREE" / "weapon/fan"；"." 停止；loop 默认 false）
local function PlayEmotion(emotion, loop)
    local payload = tostring(emotion or "seshia")
    if loop then
        payload = payload .. "|loop"
    end
    writeAndInvoke(raw_play, "qsgs_emotion.utf8", payload)
end

-- path: 相对于 QSanguosha.exe 目录的音频路径，如 "audio/skill/gdsvoice1.ogg"
-- volume: 可选音量 0.0 ~ 1.0，不传 volume 时默认自动跟随游戏配置
local function getEffectVolume()
    if not sgs.GetConfig("EnableEffects", true) then
        return nil -- 玩家在设置里关闭了音效
    end
    local vol = tonumber(sgs.GetConfig("EffectVolume", "1.0")) or 1.0
    return vol
end

local function PlayAudio(path, volume)
    if not path or path == "" then return end
    if volume == nil then
        volume = getEffectVolume()
        if volume == nil or volume <= 0 then return end
    end
    local payload = tostring(path) .. "|" .. tostring(volume)
    writeAndInvoke(raw_audio, "qsgs_audio.utf8", payload)
end

local function getBGMVolume()
    if not sgs.GetConfig("EnableBgMusic", true) then
        return nil -- 玩家在设置里关闭了背景音乐
    end
    return tonumber(sgs.GetConfig("BGMVolume", "1.0")) or 1.0
end

-- 单机/本机切 BGM（传 room 时自动走联机广播；bgm 支持 "BGM10" / "audio/system/BGM10.ogg" / "." 停止）
-- 单机 / 主菜单本机切歌（传简名或相对路径均可）
-- ChangeBGM("BGM40")
-- ChangeBGM("audio/system/BGM41.ogg")
-- ChangeBGM(".") -- 停止当前 BGM
-- 联机对局中让全房玩家同步切歌（不传 volume 则每位玩家自动沿用自己的 BGM 音量）
-- ChangeBGM("BGM40", room)
-- ChangeBGM("BGM40", 0.8, room)
local function ChangeBGM(bgm, volume, room)
    if not bgm or bgm == "" then return end
    if type(volume) == "userdata" then
        room = volume
        volume = nil
    end
    local name = tostring(bgm)

    if room ~= nil then
        local payload = "__BGM__:" .. name
        if volume ~= nil then
            payload = payload .. "|" .. tostring(volume)
        end
        room:doBroadcastNotify(sgs.CommandType.S_COMMAND_UNKNOWN, sgs.QVariant(payload))
        return
    end

    local payload = name
    if name ~= "." and name ~= "stop" then
        if volume == nil then
            volume = getBGMVolume()
            if volume == nil then return end
        end
        payload = payload .. "|" .. tostring(volume)
    end
    writeAndInvoke(raw_change_bgm, "qsgs_bgm.utf8", payload)
end

-- 动态背景函数
-- target: "menu"（主菜单） / "table"（局内牌桌） / "all"（两者同时）
-- path:   支持 .mp4 / .jpg / .jpeg / .png（传 "." 或 "stop" 恢复原静态背景）
-- loop:   可选（仅 .mp4 生效）：
--           true / nil      -> 循环播放（默认）
--           false / "once"  -> 单次播放（播完停留在最后一帧）
--           "once_restore"  -> 单次播放（播完自动恢复原静态背景）
-- room:   可选，联机局内传入 room 同步全房玩家（可省略 loop 直接写 ChangeBg("table", path, room)）
local function ChangeBg(target, path, loop, room)
    if not path or path == "" then return end
    if type(loop) == "userdata" then
        room = loop
        loop = nil
    end

    local tgt = tostring(target or "menu")
    local payload = tgt .. "|" .. tostring(path)
    if loop ~= nil then
        local mode
        if loop == false or loop == "once" or loop == "noloop" or loop == 0 then
            mode = "once"
        elseif loop == "once_restore" or loop == "restore" then
            mode = "once_restore"
        else
            mode = "loop"
        end
        payload = payload .. "|" .. mode
    end

    if room ~= nil then
        room:doBroadcastNotify(sgs.CommandType.S_COMMAND_UNKNOWN, sgs.QVariant("__BG__:HEX:" .. toHex(payload)))
        return
    end
    writeAndInvoke(raw_change_bg, "qsgs_bg.utf8", payload)
end

-- 显式挂到全局表 _G，方便 gaoda.lua 等其他脚本随时调用
_G.ToastLog = ToastLog
_G.PlayEmotion = PlayEmotion
_G.PlayAudio = PlayAudio
_G.ChangeBGM = ChangeBGM
_G.ChangeBg = ChangeBg

-- 仅在程序首次启动进入主菜单时触发，避免每建一局房间都重复播放
--[[if not sgs.Sanguosha:property("DoneLoading"):toBool() then
    ToastLog("Hello World\n高达杀 V2 已加载！")
    PlayEmotion("seshia")
	PlayAudio("audio/skill/gdsvoice1.ogg")
end]]

return {
    hidden = true,
    show = ToastLog,
    play = PlayEmotion,
	audio = PlayAudio,
	changeBGM = ChangeBGM,
	changeBG = ChangeBg
}
