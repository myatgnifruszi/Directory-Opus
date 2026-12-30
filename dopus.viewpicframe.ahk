#NoEnv
#SingleInstance Force
#Persistent

global Xmp_LabelPct := 23, Xmp_Gap := 8, Xmp_BoxW := Max(240, A_ScreenWidth * 30 // 100)
global Xmp_Viewer := "ahk_class dopus.viewpicframe", Xmp_ExifTool := "exiftool.exe"
global Xmp_MinVisible := 16
global Xmp_Wanted := StrSplit("xmp:Advisory,dc:Creator,iptcExt:CreatorIdentifier,iptcCore:CreatorAddress"
    . ",iptcCore:CreatorCity,iptcCore:CreatorRegion,iptcCore:CreatorPostalCode,iptcCore:CreatorCountry"
    . ",iptcCore:CreatorWorkEmail,iptcCore:CreatorWorkTelephone,iptcCore:CreatorWorkURL,dc:Date"
    . ",dc:Description,dc:Identifier,dc:Language,dc:Source,dc:Subject,dc:Title,dc:Type", ",")
global Xmp_Cache := {}, Xmp_Shown := "", Xmp_Callback, Xmp_HookPid := 0, Xmp_Tb
global Xmp_hBox, Xmp_hDC, Xmp_hFont, Xmp_Theme, Xmp_LineH, Xmp_EtProc := 0, Xmp_EtIn := 0, Xmp_EtOut := 0
global Xmp_Held := false, Xmp_Tracked := 0, Xmp_Seen := false, Xmp_Moving := false

Xmp_Init()

Xmp_Init() {
    Gui, Xmp:New, +HwndXmp_hBox +AlwaysOnTop -Caption +ToolWindow -DPIScale +E0x08080020
    VarSetCapacity(ncm, 504, 0), NumPut(504, ncm, 0, "uint")
    DllCall("SystemParametersInfoW", "uint", 0x29, "uint", 504, "ptr", &ncm, "uint", 0)
    Xmp_hDC := DllCall("CreateCompatibleDC", "ptr", 0, "ptr")
    Xmp_hFont := DllCall("CreateFontIndirectW", "ptr", &ncm + 408, "ptr")
    DllCall("SelectObject", "ptr", Xmp_hDC, "ptr", Xmp_hFont)
    DllCall("LoadLibrary", "str", "uxtheme")
    Xmp_Theme := DllCall("uxtheme\OpenThemeData", "ptr", Xmp_hBox, "wstr", "Window", "ptr")
    Xmp_LineH := Xmp_TextHeight("Ag", Xmp_BoxW)

    Xmp_Tb := ComObjCreate("{56FDF344-FD6D-11d0-958A-006097C9A090}", "{602D4995-B13A-429b-A66E-1935E44F4317}")
    DllCall(NumGet(NumGet(Xmp_Tb+0) + 3*A_PtrSize), "ptr", Xmp_Tb)

    OnExit("Xmp_Cleanup")
    Xmp_EtStart()
    Xmp_Callback := RegisterCallback("Xmp_OnEvent")
    Xmp_Hook(0x0003, 0x0003)    ; foreground
    Xmp_Hook(0x0016, 0x0017)    ; minimize start/end
    OnMessage(0x007E, "Xmp_OnDisplayChange")
    OnMessage(0x00FF, "Xmp_OnInput")
    WinGet, list, List, %Xmp_Viewer%
    Loop, %list% {
        hwnd := list%A_Index%
        Xmp_Mark(hwnd, 1)
        WinGet, pid, PID, ahk_id %hwnd%
        Xmp_Attach(pid)
    }
    Xmp_Sync()
}

; The active viewer, otherwise one that is still on screen
Xmp_Current() {
    if (hwnd := WinActive(Xmp_Viewer))
        return hwnd
    if (Xmp_InSight(Xmp_Tracked) && WinExist(Xmp_Viewer " ahk_id " Xmp_Tracked))
        return Xmp_Tracked
    WinGet, list, List, %Xmp_Viewer%
    Loop, %list%
        if (Xmp_InSight(list%A_Index%))
            return list%A_Index%
    return 0
}

; True if a visible window above the box overlaps it
Xmp_IsCovered() {
    VarSetCapacity(a, 16, 0), VarSetCapacity(b, 16, 0), VarSetCapacity(c, 16, 0)
    DllCall("GetWindowRect", "ptr", Xmp_hBox, "ptr", &a)
    h := Xmp_hBox
    while (h := DllCall("GetWindow", "ptr", h, "uint", 3, "ptr")) {
        if (!DllCall("IsWindowVisible", "ptr", h) || DllCall("IsIconic", "ptr", h))
            continue
        cloaked := 0
        DllCall("dwmapi\DwmGetWindowAttribute", "ptr", h, "uint", 14, "uint*", cloaked, "uint", 4)
        DllCall("GetWindowRect", "ptr", h, "ptr", &b)
        if (!cloaked && DllCall("IntersectRect", "ptr", &c, "ptr", &a, "ptr", &b))
            return true
    }
    return false
}

Xmp_Raise() {
    if (Xmp_Shown != "" && !Xmp_Held && Xmp_IsCovered())
        Xmp_Place(Xmp_hBox, -1)
}

; Watches window order only while the box is in use
Xmp_WatchOrder(on) {
    static hook := 0, callback := 0
    if (on && !hook) {
        if (!callback)
            callback := RegisterCallback("Xmp_OnOrder")
        hook := DllCall("SetWinEventHook", "uint", 0x8002, "uint", 0x8004, "ptr", 0, "ptr", callback
            , "uint", 0, "uint", 0, "uint", 2, "ptr")
    } else if (!on && hook) {
        DllCall("UnhookWinEvent", "ptr", hook)
        hook := 0
    }
}

Xmp_OnOrder(hook, event, hwnd, idObject, idChild, thread, time) {
    Critical
    if (event = 0x8003 || hwnd = Xmp_hBox)
        return
    if (event = 0x8002 && (idObject & 0xFFFFFFFF))
        return
    root := DllCall("GetAncestor", "ptr", hwnd, "uint", 2, "ptr")
    if (root = hwnd || root = Xmp_Tracked || hwnd = DllCall("GetDesktopWindow", "ptr"))
        Xmp_Raise()
}

Xmp_ListenClicks(on) {
    static state := false
    if (on = state)
        return
    state := on
    VarSetCapacity(rid, 8 + A_PtrSize, 0)
    NumPut(1, rid, 0, "ushort"), NumPut(2, rid, 2, "ushort")    ; mouse
    NumPut(on ? 0x100 : 0x1, rid, 4, "uint")                   ; listen or remove
    NumPut(on ? A_ScriptHwnd : 0, rid, 8, "ptr")
    DllCall("RegisterRawInputDevices", "ptr", &rid, "uint", 1, "uint", 8 + A_PtrSize)
    Xmp_Held := on && Xmp_LeftDown()
}

Xmp_LeftDown() {
    SysGet, swapped, 23
    return DllCall("GetAsyncKeyState", "int", swapped ? 2 : 1, "short") & 0x8000
}

Xmp_OnInput(wParam, lParam) {
    Critical
    header := 8 + 2 * A_PtrSize, size := header + 24
    VarSetCapacity(raw, size, 0)
    if (DllCall("GetRawInputData", "ptr", lParam, "uint", 0x10000003, "ptr", &raw
        , "uint*", size, "uint", header, "int") < 1)
        return
    buttons := NumGet(raw, header + 4, "ushort")
    if (!(buttons & 0xF))    ; movement or other buttons
        return
    SysGet, swapped, 23
    if (buttons & (swapped ? 0x4 : 0x1)) {
        Xmp_Held := true
        DllCall("ShowWindow", "ptr", Xmp_hBox, "int", 0)
    }
    if (buttons & (swapped ? 0x8 : 0x2)) {
        Xmp_Held := false
        if (Xmp_Shown != "" && Xmp_InSight(Xmp_Current())) {
            DllCall("ShowWindow", "ptr", Xmp_hBox, "int", 8)
            Xmp_KeepOnTop()
            Xmp_Raise()
        }
    }
}

Xmp_InSight(hwnd) {
    if (!hwnd || !DllCall("IsWindowVisible", "ptr", hwnd) || DllCall("IsIconic", "ptr", hwnd))
        return false
    cloaked := 0
    DllCall("dwmapi\DwmGetWindowAttribute", "ptr", hwnd, "uint", 14, "uint*", cloaked, "uint", 4)
    if (cloaked)
        return false
    VarSetCapacity(rc, 16, 0)
    DllCall("GetWindowRect", "ptr", hwnd, "ptr", &rc)
    NumPut(NumGet(rc, 0, "int") + Xmp_MinVisible, rc, 0, "int")
    NumPut(NumGet(rc, 4, "int") + Xmp_MinVisible, rc, 4, "int")
    NumPut(NumGet(rc, 8, "int") - Xmp_MinVisible, rc, 8, "int")
    NumPut(NumGet(rc, 12, "int") - Xmp_MinVisible, rc, 12, "int")
    return DllCall("MonitorFromRect", "ptr", &rc, "uint", 0, "ptr") != 0
}

Xmp_Hook(min, max, pid := 0) {
    return DllCall("SetWinEventHook", "uint", min, "uint", max, "ptr", 0, "ptr", Xmp_Callback
        , "uint", pid, "uint", 0, "uint", 2, "ptr")
}

Xmp_Attach(pid) {
    static hooks := []
    if (pid = Xmp_HookPid)
        return
    for _, h in hooks
        DllCall("UnhookWinEvent", "ptr", h)
    hooks := [Xmp_Hook(0x000A, 0x000B, pid)     ; move/size start, end
            , Xmp_Hook(0x8001, 0x8003, pid)     ; destroy, show, hide
            , Xmp_Hook(0x800B, 0x800C, pid)     ; location, title
            , Xmp_Hook(0x8017, 0x8018, pid)]    ; cloak, uncloak
    Xmp_HookPid := pid
}

Xmp_OnEvent(hook, event, hwnd, idObject, idChild, thread, time) {
    Critical
    if (idObject & 0xFFFFFFFF)
        return
    if (hwnd != Xmp_Tracked && hwnd != DllCall("GetDesktopWindow", "ptr")
        && DllCall("GetAncestor", "ptr", hwnd, "uint", 2, "ptr") != hwnd)
        return
    isViewer := hwnd = Xmp_Tracked || WinExist(Xmp_Viewer " ahk_id " hwnd)
    if (event = 0x000A || event = 0x000B) {
        if (!isViewer)
            return
        Xmp_Moving := (event = 0x000A)
        if (!Xmp_Moving)
            Xmp_Moved(hwnd)
        return
    }
    if (event >= 0x8000 && !isViewer)
        return
    if (event = 0x800B) {
        if (!Xmp_Moving)
            Xmp_Moved(hwnd)
        return
    }
    if (event = 0x0003)
        Xmp_Moving := false
    if (isViewer && DllCall("IsWindow", "ptr", hwnd))
        Xmp_Mark(hwnd, 1)
    Xmp_Sync()
}

Xmp_Moved(hwnd) {
    if (DllCall("IsWindow", "ptr", hwnd))
        Xmp_Mark(hwnd, 1)
    if (Xmp_InSight(Xmp_Current()) != Xmp_Seen)
        Xmp_Sync()
    else
        Xmp_Raise()
}

Xmp_OnDisplayChange() {
    Xmp_Sync()
}

Xmp_Mark(hwnd, on) {
    DllCall(NumGet(NumGet(Xmp_Tb+0) + 8*A_PtrSize), "ptr", Xmp_Tb, "ptr", hwnd, "int", on)
}

Xmp_Place(hwnd, after) {
    DllCall("SetWindowPos", "ptr", hwnd, "ptr", after, "int", 0, "int", 0, "int", 0, "int", 0, "uint", 0x213)
}

Xmp_KeepOnTop() {
    static busy := false
    vw := WinActive(Xmp_Viewer)
    if (busy || !vw || DllCall("IsIconic", "ptr", vw))
        return
    busy := true
    WinGet, ex, ExStyle, ahk_id %vw%
    if (!(ex & 8) || Xmp_Covered(vw))
        Xmp_Place(vw, -1), Xmp_Place(Xmp_hBox, -1), Xmp_Place(vw, Xmp_hBox)
    busy := false
}

Xmp_Covered(vw) {
    DllCall("GetWindowThreadProcessId", "ptr", vw, "uint*", vpid)
    VarSetCapacity(a, 16, 0), VarSetCapacity(b, 16, 0), VarSetCapacity(c, 16, 0)
    DllCall("GetWindowRect", "ptr", vw, "ptr", &a)
    h := vw, boxAbove := false
    while (h := DllCall("GetWindow", "ptr", h, "uint", 3, "ptr")) {
        if (h = Xmp_hBox)
            boxAbove := true
        DllCall("GetWindowThreadProcessId", "ptr", h, "uint*", pid)
        if (h = Xmp_hBox || pid = vpid || !DllCall("IsWindowVisible", "ptr", h))
            continue
        cloaked := 0
        DllCall("dwmapi\DwmGetWindowAttribute", "ptr", h, "uint", 14, "uint*", cloaked, "uint", 4)
        DllCall("GetWindowRect", "ptr", h, "ptr", &b)
        if (!cloaked && DllCall("IntersectRect", "ptr", &c, "ptr", &a, "ptr", &b))
            return true
    }
    return !boxAbove && DllCall("IsWindowVisible", "ptr", Xmp_hBox)
}

Xmp_Hide() {
    Xmp_WatchOrder(false)
    DllCall("ShowWindow", "ptr", Xmp_hBox, "int", 0)
    Xmp_Shown := ""
}

Xmp_Sync() {
    static busy := false, again := false
    SetBatchLines, -1
    if (busy) {
        again := true
        return
    }
    busy := true
    Loop {
        again := false
        stale := Xmp_Refresh()
    } Until !(stale || again)
    Xmp_KeepOnTop()
    Xmp_Raise()
    busy := false
}

Xmp_Refresh() {
    hwnd := Xmp_Current()
    Xmp_ListenClicks(hwnd != 0)
    if (hwnd) {
        Xmp_Tracked := hwnd
        WinGet, pid, PID, ahk_id %hwnd%
        Xmp_Attach(pid)
    }
    Xmp_Seen := Xmp_InSight(hwnd)
    if (!Xmp_Seen)
        return Xmp_Hide()
    path := Xmp_ViewerFile(hwnd)
    if (path = "")
        return Xmp_Hide()
    FileGetTime, modified, %path%
    id := path "|" modified
    if (hwnd "|" id = Xmp_Shown)
        return
    ; The old box stays on screen while the new file is read
    if !(fields := Xmp_Cache[id]) {
        if !(fields := Xmp_Read(path))
            return Xmp_Hide()
        if (Xmp_Cache.Count() >= 500)
            Xmp_Cache := {}
        Xmp_Cache[id] := fields
    }
    if (Xmp_Current() != hwnd || !Xmp_InSight(hwnd) || Xmp_ViewerFile(hwnd) != path)
        return true
    if (!fields.Length())
        return Xmp_Hide()
    Xmp_Shown := hwnd "|" id
    Xmp_Draw(fields)    ; replaces the old content in place
    Xmp_WatchOrder(true)
}

Xmp_ViewerFile(hwnd) {
    WinGetTitle, title, ahk_id %hwnd%
    title := Trim(title)
    if (SubStr(title, 1, 2) != "\\" && (p := RegExMatch(title, "[A-Za-z]:[\\/]")))
        title := SubStr(title, p)
    attr := FileExist(title)
    if (attr = "" || InStr(attr, "D") || title ~= "i)\.(zip|rar|7z|cbz|cbr|cb7|tar|gz)$")
        return ""
    return title
}

Xmp_Read(path) {
    raw := Xmp_EtQuery("-G1`n-s`n-XMP:all`n-api`nFilter=s/\r?\n/<br>/g`n-charset`nfilename=UTF8`n" path "`n-execute`n")
    if (raw = "")
        return
    tags := {}, names := {}, fields := []
    Loop, Parse, raw, `n, `r
    {
        if !RegExMatch(A_LoopField, "^\[XMP-([^\]]+)\]\s+([^\s:]+)\s*:\s*(.*)$", m)
            continue
        val := Trim(StrReplace(m3, "<br>", "`n"), " `t`n")
        r := {label: m2, val: RegExReplace(val, "^(\d{4}):(\d\d):(\d\d) ", "$1-$2-$3T")}
        tags[m1 ":" m2] := r
        if (!names.HasKey(m2))
            names[m2] := r
    }
    for _, want in Xmp_Wanted {
        r := tags.HasKey(want) ? tags[want] : names[RegExReplace(want, "^.*:")]
        if (IsObject(r) && !r.used)
            fields.Push(r), r.used := true
    }
    return fields
}

Xmp_EtStart() {
    if (Xmp_EtProc)
        return true
    x64 := A_PtrSize = 8
    VarSetCapacity(sa, A_PtrSize * 3, 0)
    NumPut(A_PtrSize * 3, sa, 0, "uint"), NumPut(1, sa, A_PtrSize * 2, "int")
    DllCall("CreatePipe", "ptr*", inR, "ptr*", Xmp_EtIn, "ptr", &sa, "uint", 65536)
    DllCall("CreatePipe", "ptr*", Xmp_EtOut, "ptr*", outW, "ptr", &sa, "uint", 65536)
    DllCall("SetHandleInformation", "ptr", Xmp_EtIn, "uint", 1, "uint", 0)
    DllCall("SetHandleInformation", "ptr", Xmp_EtOut, "uint", 1, "uint", 0)
    VarSetCapacity(si, size := x64 ? 104 : 68, 0), NumPut(size, si, 0, "uint")
    NumPut(0x100, si, x64 ? 60 : 44, "uint")
    NumPut(inR, si, x64 ? 80 : 56, "ptr")
    NumPut(outW, si, x64 ? 88 : 60, "ptr")
    NumPut(outW, si, x64 ? 96 : 64, "ptr")
    VarSetCapacity(pi, A_PtrSize * 2 + 8, 0)
    cmd := """" Xmp_ExifTool """ -stay_open True -@ -"
    ok := DllCall("CreateProcessW", "ptr", 0, "str", cmd, "ptr", 0, "ptr", 0, "int", 1
        , "uint", 0x08000000, "ptr", 0, "ptr", 0, "ptr", &si, "ptr", &pi)
    DllCall("CloseHandle", "ptr", inR), DllCall("CloseHandle", "ptr", outW)
    if (!ok)
        return Xmp_EtStop()
    Xmp_EtProc := NumGet(pi, 0, "ptr")
    DllCall("CloseHandle", "ptr", NumGet(pi, A_PtrSize, "ptr"))
    return true
}

Xmp_EtSend(text) {
    VarSetCapacity(buf, StrPut(text, "UTF-8"), 0)
    n := StrPut(text, &buf, "UTF-8") - 1
    return DllCall("WriteFile", "ptr", Xmp_EtIn, "ptr", &buf, "uint", n, "uint*", done, "ptr", 0)
}

Xmp_EtQuery(args) {
    static buf, cap := 1048576, init := VarSetCapacity(buf, cap, 0)
    if (!Xmp_EtStart() || !Xmp_EtSend(args))
        return Xmp_EtStop()
    len := 0
    while (len < cap && DllCall("ReadFile", "ptr", Xmp_EtOut, "ptr", &buf + len
        , "uint", cap - len, "uint*", got, "ptr", 0) && got) {
        len += got
        if (got >= 7) {
            tail := StrGet(&buf + Max(0, len - 32), Min(len, 32), "UTF-8")
            if InStr(tail, "{ready}")
                return StrGet(&buf, len, "UTF-8")
        }
    }
    if (len > 0) {
        raw := StrGet(&buf, len, "UTF-8")
        if InStr(raw, "{ready}")
            return raw
    }
    Xmp_EtStop()
}

Xmp_EtStop() {
    if (Xmp_EtProc) {
        Xmp_EtSend("-stay_open`nFalse`n")
        DllCall("CloseHandle", "ptr", Xmp_EtProc)
    }
    for _, h in [Xmp_EtIn, Xmp_EtOut]
        if (h)
            DllCall("CloseHandle", "ptr", h)
    Xmp_EtProc := Xmp_EtIn := Xmp_EtOut := 0
}

Xmp_Cleanup() {
    Xmp_ListenClicks(false)
    Xmp_WatchOrder(false)
    WinGet, list, List, %Xmp_Viewer%
    Loop, %list% {
        Xmp_Mark(list%A_Index%, 0)
        WinSet, AlwaysOnTop, Off, % "ahk_id " list%A_Index%
    }
    Xmp_EtStop()
    if (Xmp_hFont)
        DllCall("DeleteObject", "ptr", Xmp_hFont)
    if (Xmp_hDC)
        DllCall("DeleteDC", "ptr", Xmp_hDC)
}

Xmp_WriteRect(ByRef rc, x, y, w, h) {
    NumPut(x, rc, 0, "int"), NumPut(y, rc, 4, "int")
    NumPut(x + w, rc, 8, "int"), NumPut(y + h, rc, 12, "int")
}

Xmp_TextHeight(text, width) {
    static rc, init := VarSetCapacity(rc, 16, 0)
    Xmp_WriteRect(rc, 0, 0, width, 0)
    return DllCall("DrawTextW", "ptr", Xmp_hDC, "wstr", text, "int", -1, "ptr", &rc, "uint", 0x2C10)
}

Xmp_DrawLine(text, x, y, w, h, flags) {
    static rc, opt, size := 56 + 2 * A_PtrSize
    static init := (VarSetCapacity(rc, 16, 0), VarSetCapacity(opt, size, 0), NumPut(size, opt, 0, "uint"), NumPut(0x2001, opt, 4, "uint"), NumPut(0xFFFFFF, opt, 8, "uint"))
    Xmp_WriteRect(rc, x, y, w, h)
    DllCall("uxtheme\DrawThemeTextEx", "ptr", Xmp_Theme, "ptr", Xmp_hDC, "int", 0, "int", 0
        , "wstr", text, "int", -1, "uint", flags, "ptr", &rc, "ptr", &opt)
}

Xmp_Draw(fields) {
    col := Xmp_BoxW * Xmp_LabelPct // 100, rows := [], full := [], total := 0
    for _, f in fields {
        h := Max(Xmp_TextHeight(f.val, Xmp_BoxW - col), Xmp_LineH)
        rows.Push(h), full.Push(h), total += h
    }
    while (total > A_ScreenHeight) {
        best := 0, bestH := 2 * Xmp_LineH
        for i, h in rows
            if (h >= bestH)
                best := i, bestH := h
        if (!best)
            break
        rows[best] -= Xmp_LineH, total -= Xmp_LineH
    }
    height := Min(total, A_ScreenHeight)

    VarSetCapacity(bi, 40, 0)
    NumPut(40, bi, 0, "uint"), NumPut(Xmp_BoxW, bi, 4, "int"), NumPut(-height, bi, 8, "int")
    NumPut(1, bi, 12, "ushort"), NumPut(32, bi, 14, "ushort")
    hbm := DllCall("CreateDIBSection", "ptr", Xmp_hDC, "ptr", &bi, "uint", 0, "ptr*", bits, "ptr", 0, "uint", 0, "ptr")
    old := DllCall("SelectObject", "ptr", Xmp_hDC, "ptr", hbm, "ptr")

    NumPut(0xAA000000, bits + 0, "uint")
    done := 4, bytes := Xmp_BoxW * height * 4
    while (done < bytes) {
        n := Min(done, bytes - done)
        DllCall("RtlMoveMemory", "ptr", bits + done, "ptr", bits, "ptr", n)
        done += n
    }

    y := 0
    for i, f in fields {
        Xmp_DrawLine(f.label, 0, y, col - Xmp_Gap, Xmp_LineH, 0x8822)
        Xmp_DrawLine(f.val, col, y, Xmp_BoxW - col, rows[i], rows[i] < full[i] ? 0xA810 : 0x2810)
        y += rows[i]
    }

    VarSetCapacity(pos, 8, 0)
    VarSetCapacity(size, 8, 0), NumPut(Xmp_BoxW, size, 0, "int"), NumPut(height, size, 4, "int")
    DllCall("UpdateLayeredWindow", "ptr", Xmp_hBox, "ptr", 0, "ptr", &pos, "ptr", &size
        , "ptr", Xmp_hDC, "ptr", &pos, "uint", 0, "uint*", 0x01FF0000, "uint", 2)
    Xmp_Held := Xmp_Held && Xmp_LeftDown()
    flags := Xmp_Held ? 0x13 : 0x53
    DllCall("SetWindowPos", "ptr", Xmp_hBox, "ptr", -1, "int", 0, "int", 0, "int", 0, "int", 0, "uint", flags)
    DllCall("SelectObject", "ptr", Xmp_hDC, "ptr", old, "ptr")
    DllCall("DeleteObject", "ptr", hbm)
}
