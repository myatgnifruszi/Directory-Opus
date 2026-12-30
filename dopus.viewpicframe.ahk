#NoEnv
#SingleInstance Force
#Persistent
#KeyHistory 0
ListLines, Off
SetBatchLines, -1

global LabelPct := 23, Gap := 8, BoxW := Max(240, A_ScreenWidth * 30 // 100)
global Viewer := "ahk_class dopus.viewpicframe", ExifTool := "exiftool.exe"
global Wanted := StrSplit("xmp:Advisory,dc:Creator,iptcExt:CreatorIdentifier,iptcCore:CreatorAddress"
    . ",iptcCore:CreatorCity,iptcCore:CreatorRegion,iptcCore:CreatorPostalCode,iptcCore:CreatorCountry"
    . ",iptcCore:CreatorWorkEmail,iptcCore:CreatorWorkTelephone,iptcCore:CreatorWorkURL,dc:Date"
    . ",dc:Description,dc:Identifier,dc:Language,dc:Source,dc:Subject,dc:Title,dc:Type", ",")
global Cache := {}, Shown := "", Callback, HookPid := 0, Tb
global hBox, hDC, Theme, LineH, EtProc := 0, EtIn := 0, EtOut := 0
global Held := 0                                   ; viewer hwnd while LButton is held on it

Init()
return

; "~" passes the click through natively, "*" also matches with Ctrl/Shift/Alt/Win
~*LButton::Press()
~*LButton Up::Release()

Init() {
    Gui, Xmp:New, +HwndhBox +AlwaysOnTop -Caption +ToolWindow -DPIScale +E0x08080020
    VarSetCapacity(ncm, 504, 0), NumPut(504, ncm, 0, "uint")
    DllCall("SystemParametersInfoW", "uint", 0x29, "uint", 504, "ptr", &ncm, "uint", 0)
    hDC := DllCall("CreateCompatibleDC", "ptr", 0, "ptr")
    DllCall("SelectObject", "ptr", hDC, "ptr", DllCall("CreateFontIndirectW", "ptr", &ncm + 408, "ptr"))
    DllCall("LoadLibrary", "str", "uxtheme")
    Theme := DllCall("uxtheme\OpenThemeData", "ptr", hBox, "wstr", "Window", "ptr")
    LineH := TextHeight("Ag", BoxW)

    ; ITaskbarList2
    Tb := ComObjCreate("{56FDF344-FD6D-11d0-958A-006097C9A090}", "{602D4995-B13A-429b-A66E-1935E44F4317}")
    DllCall(NumGet(NumGet(Tb+0) + 3*A_PtrSize), "ptr", Tb)

    OnExit("Cleanup")
    EtStart()
    Callback := RegisterCallback("OnEvent")
    for _, e in [0x0003, 0x0017, 0x8002, 0x8004]
        Hook(e, e)
    WinGet, list, List, %Viewer%
    Loop, %list%
        Mark(list%A_Index%, 1)
    KeepOnTop()
    Sync()
}

Press() {
    Critical
    MouseGetPos,,, win                             ; the click-through overlay is normally skipped
    if (win = hBox)
        win := WinActive(Viewer)
    if !(win && WinExist(Viewer " ahk_id " win))
        return
    Held := win                                    ; set first so every restack sees it
    Place(win, -1), Place(hBox, win)
    SetTimer, CheckRelease, 30
}

Release() {
    Critical
    if (!Held)
        return
    vw := Held, Held := 0
    SetTimer, CheckRelease, Off
    if (DllCall("IsWindow", "ptr", vw) && !DllCall("IsIconic", "ptr", vw))
        Place(vw, -1), Place(hBox, -1)
}

; Safety net for a lost button-up (UAC prompt, lock screen, elevated window, closed viewer)
CheckRelease() {
    if (!(DllCall("GetAsyncKeyState", "int", 1, "short") & 0x8000) || !DllCall("IsWindow", "ptr", Held))
        Release()
}

Hook(min, max, pid := 0) {
    return DllCall("SetWinEventHook", "uint", min, "uint", max, "ptr", 0, "ptr", Callback
        , "uint", pid, "uint", 0, "uint", 2, "ptr")
}

OnEvent(hook, event, hwnd, idObject, idChild, thread, time) {
    Critical
    if (hwnd != DllCall("GetDesktopWindow", "ptr")) {
        if (idObject & 0xFFFFFFFF) || DllCall("GetAncestor", "ptr", hwnd, "uint", 2, "ptr") != hwnd
            return
        if (event != 0x8004 && WinExist(Viewer " ahk_id " hwnd))
            Mark(hwnd, 1)
    }
    KeepOnTop()
    if (event = 0x0003 || event = 0x800C)
        Sync()
}

Mark(hwnd, on) {                                   ; MarkFullscreenWindow
    DllCall(NumGet(NumGet(Tb+0) + 8*A_PtrSize), "ptr", Tb, "ptr", hwnd, "int", on)
}

Place(hwnd, after) {
    DllCall("SetWindowPos", "ptr", hwnd, "ptr", after, "int", 0, "int", 0, "int", 0, "int", 0, "uint", 0x213)
}

KeepOnTop() {
    static busy := false
    vw := Held ? Held : WinExist(Viewer)
    if (busy || !vw || DllCall("IsIconic", "ptr", vw))
        return
    busy := true
    WinGet, ex, ExStyle, ahk_id %vw%
    if (!(ex & 8) || Covered(vw)) {
        Place(vw, -1)
        if (Held)
            Place(hBox, vw)                        ; overlay directly below the viewer
        else
            Place(hBox, -1), Place(vw, hBox)       ; overlay directly above the viewer
    }
    busy := false
}

; True if another app overlaps the viewer, or the overlay is on the wrong side of it
Covered(vw) {
    DllCall("GetWindowThreadProcessId", "ptr", vw, "uint*", vpid)
    VarSetCapacity(a, 16), VarSetCapacity(b, 16), VarSetCapacity(c, 16)
    DllCall("GetWindowRect", "ptr", vw, "ptr", &a)
    h := vw, boxAbove := false
    while (h := DllCall("GetWindow", "ptr", h, "uint", 3, "ptr")) {
        if (h = hBox)
            boxAbove := true
        DllCall("GetWindowThreadProcessId", "ptr", h, "uint*", pid)
        if (h = hBox || pid = vpid || !DllCall("IsWindowVisible", "ptr", h))
            continue
        cloaked := 0
        DllCall("dwmapi\DwmGetWindowAttribute", "ptr", h, "uint", 14, "uint*", cloaked, "uint", 4)
        DllCall("GetWindowRect", "ptr", h, "ptr", &b)
        if (!cloaked && DllCall("IntersectRect", "ptr", &c, "ptr", &a, "ptr", &b))
            return true
    }
    wrongSide := (boxAbove = (Held != 0))
    return wrongSide && DllCall("IsWindowVisible", "ptr", hBox)
}

Hide() {
    DllCall("ShowWindow", "ptr", hBox, "int", 0)
    Shown := ""
}

Sync() {
    static busy := false, again := false
    if (busy) {
        again := true
        return
    }
    busy := true
    Loop {
        again := false
        stale := Refresh()
    } Until !(stale || again)
    busy := false
}

Refresh() {
    static nameHook := 0
    if !(hwnd := WinActive(Viewer))
        return Hide()
    WinGet, pid, PID, ahk_id %hwnd%
    if (pid != HookPid) {
        if (nameHook)
            DllCall("UnhookWinEvent", "ptr", nameHook)
        nameHook := Hook(0x800B, 0x800C, pid), HookPid := pid
    }
    path := ViewerFile(hwnd)
    if (path = "")
        return Hide()
    FileGetTime, modified, %path%
    id := path "|" modified
    if (hwnd "|" id = Shown)
        return
    Hide()
    if !(fields := Cache[id]) {
        if !(fields := ReadXmp(path))
            return
        if (Cache.Count() >= 500)
            Cache := {}
        Cache[id] := fields
    }
    if (WinActive(Viewer) != hwnd || ViewerFile(hwnd) != path)
        return true
    if (fields.Length()) {
        Draw(fields)
        Shown := hwnd "|" id
    }
}

; Exact file in the title only; no guessing, no archives
ViewerFile(hwnd) {
    WinGetTitle, title, ahk_id %hwnd%
    title := Trim(title)
    if (SubStr(title, 1, 2) != "\\" && (p := RegExMatch(title, "[A-Za-z]:[\\/]")))
        title := SubStr(title, p)
    attr := FileExist(title)
    if (attr = "" || InStr(attr, "D") || title ~= "i)\.(zip|rar|7z|cbz|cbr|cb7|tar|gz)$")
        return ""
    return title
}

ReadXmp(path) {
    raw := EtQuery("-G1`n-s`n-XMP:all`n-api`nFilter=s/\r?\n/<br>/g`n-charset`nfilename=UTF8`n" path "`n-execute`n")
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
    for _, want in Wanted {
        r := tags.HasKey(want) ? tags[want] : names[RegExReplace(want, "^.*:")]
        if (IsObject(r) && !r.used)
            fields.Push(r), r.used := true
    }
    return fields
}

EtStart() {
    if (EtProc)
        return true
    x64 := A_PtrSize = 8
    VarSetCapacity(sa, A_PtrSize * 3, 0)
    NumPut(A_PtrSize * 3, sa, 0, "uint"), NumPut(1, sa, A_PtrSize * 2, "int")
    DllCall("CreatePipe", "ptr*", inR, "ptr*", EtIn, "ptr", &sa, "uint", 65536)
    DllCall("CreatePipe", "ptr*", EtOut, "ptr*", outW, "ptr", &sa, "uint", 65536)
    DllCall("SetHandleInformation", "ptr", EtIn, "uint", 1, "uint", 0)
    DllCall("SetHandleInformation", "ptr", EtOut, "uint", 1, "uint", 0)
    VarSetCapacity(si, size := x64 ? 104 : 68, 0), NumPut(size, si, 0, "uint")
    NumPut(0x100, si, x64 ? 60 : 44, "uint")
    NumPut(inR, si, x64 ? 80 : 56, "ptr")
    NumPut(outW, si, x64 ? 88 : 60, "ptr")
    NumPut(outW, si, x64 ? 96 : 64, "ptr")
    VarSetCapacity(pi, A_PtrSize * 2 + 8, 0)
    cmd := """" ExifTool """ -stay_open True -@ -"
    ok := DllCall("CreateProcessW", "ptr", 0, "str", cmd, "ptr", 0, "ptr", 0, "int", 1
        , "uint", 0x08000000, "ptr", 0, "ptr", 0, "ptr", &si, "ptr", &pi)
    DllCall("CloseHandle", "ptr", inR), DllCall("CloseHandle", "ptr", outW)
    if (!ok)
        return EtStop()
    EtProc := NumGet(pi, 0, "ptr")
    DllCall("CloseHandle", "ptr", NumGet(pi, A_PtrSize, "ptr"))
    return true
}

EtSend(text) {
    VarSetCapacity(buf, StrPut(text, "UTF-8"), 0)
    n := StrPut(text, &buf, "UTF-8") - 1
    return DllCall("WriteFile", "ptr", EtIn, "ptr", &buf, "uint", n, "uint*", done, "ptr", 0)
}

EtQuery(args) {
    static buf, cap := 1048576, init := VarSetCapacity(buf, cap, 0)
    if (!EtStart() || !EtSend(args))
        return EtStop()
    len := 0
    while (len < cap && DllCall("ReadFile", "ptr", EtOut, "ptr", &buf + len
        , "uint", cap - len, "uint*", got, "ptr", 0) && got) {
        len += got
        raw := StrGet(&buf, len, "UTF-8")
        if InStr(raw, "{ready}")
            return raw
    }
    EtStop()
}

EtStop() {
    if (EtProc) {
        EtSend("-stay_open`nFalse`n")
        DllCall("CloseHandle", "ptr", EtProc)
    }
    for _, h in [EtIn, EtOut]
        if (h)
            DllCall("CloseHandle", "ptr", h)
    EtProc := EtIn := EtOut := 0
}

Cleanup() {
    WinGet, list, List, %Viewer%
    Loop, %list% {
        Mark(list%A_Index%, 0)
        WinSet, AlwaysOnTop, Off, % "ahk_id " list%A_Index%
    }
    EtStop()
}

SetRect(ByRef rc, x, y, w, h) {
    VarSetCapacity(rc, 16, 0)
    NumPut(x, rc, 0, "int"), NumPut(y, rc, 4, "int")
    NumPut(x + w, rc, 8, "int"), NumPut(y + h, rc, 12, "int")
}

TextHeight(text, width) {
    SetRect(rc, 0, 0, width, 0)
    return DllCall("DrawTextW", "ptr", hDC, "wstr", text, "int", -1, "ptr", &rc, "uint", 0x2C10)
}

DrawLine(text, x, y, w, h, flags) {
    static size := 56 + 2 * A_PtrSize
    SetRect(rc, x, y, w, h), VarSetCapacity(opt, size, 0)
    NumPut(size, opt, 0, "uint"), NumPut(0x2001, opt, 4, "uint"), NumPut(0xFFFFFF, opt, 8, "uint")
    DllCall("uxtheme\DrawThemeTextEx", "ptr", Theme, "ptr", hDC, "int", 0, "int", 0
        , "wstr", text, "int", -1, "uint", flags, "ptr", &rc, "ptr", &opt)
}

Draw(fields) {
    col := BoxW * LabelPct // 100, rows := [], full := [], total := 0
    for _, f in fields {
        h := Max(TextHeight(f.val, BoxW - col), LineH)
        rows.Push(h), full.Push(h), total += h
    }
    while (total > A_ScreenHeight) {
        best := 0, bestH := 2 * LineH
        for i, h in rows
            if (h >= bestH)
                best := i, bestH := h
        if (!best)
            break
        rows[best] -= LineH, total -= LineH
    }
    height := Min(total, A_ScreenHeight)

    VarSetCapacity(bi, 40, 0)
    NumPut(40, bi, 0, "uint"), NumPut(BoxW, bi, 4, "int"), NumPut(-height, bi, 8, "int")
    NumPut(1, bi, 12, "ushort"), NumPut(32, bi, 14, "ushort")
    hbm := DllCall("CreateDIBSection", "ptr", hDC, "ptr", &bi, "uint", 0, "ptr*", bits, "ptr", 0, "uint", 0, "ptr")
    old := DllCall("SelectObject", "ptr", hDC, "ptr", hbm, "ptr")

    NumPut(0xAA000000, bits + 0, "uint")           ; translucent black
    done := 4, bytes := BoxW * height * 4
    while (done < bytes) {
        n := Min(done, bytes - done)
        DllCall("RtlMoveMemory", "ptr", bits + done, "ptr", bits, "ptr", n)
        done += n
    }

    y := 0
    for i, f in fields {
        DrawLine(f.label, 0, y, col - Gap, LineH, 0x8822)
        DrawLine(f.val, col, y, BoxW - col, rows[i], rows[i] < full[i] ? 0xA810 : 0x2810)
        y += rows[i]
    }

    VarSetCapacity(pos, 8, 0)
    VarSetCapacity(size, 8, 0), NumPut(BoxW, size, 0, "int"), NumPut(height, size, 4, "int")
    DllCall("UpdateLayeredWindow", "ptr", hBox, "ptr", 0, "ptr", &pos, "ptr", &size
        , "ptr", hDC, "ptr", &pos, "uint", 0, "uint*", 0x01FF0000, "uint", 2)
    ; show below the held viewer, otherwise at the top of the topmost band
    DllCall("SetWindowPos", "ptr", hBox, "ptr", Held ? Held : -1, "int", 0, "int", 0, "int", 0, "int", 0, "uint", 0x53)
    DllCall("SelectObject", "ptr", hDC, "ptr", old, "ptr")
    DllCall("DeleteObject", "ptr", hbm)
}
