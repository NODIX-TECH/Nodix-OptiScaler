namespace NODIX_OPTICSALER.Services

open System
open System.Collections.Generic
open System.Diagnostics
open System.IO
open System.Security.Cryptography
open System.Text
open System.Text.Json
open System.Text.RegularExpressions
open NODIX_OPTICSALER.Models

/// Installs the NODIX OptiScaler release on a game.
///
/// Ported from DLSS 5 MANAGER's ModInstaller (OptiScaler route): every file it
/// writes is tracked, an original it replaces is backed up once, and a record
/// is kept under %LOCALAPPDATA%\NODIX OptiScaler\Installs. What lands in the
/// game folder is what NODIX_OptiScaler_Release\setup_windows.bat leaves there.
module OptiInstaller =

    [<CLIMutable>]
    type InstalledFile =
        { TargetPath: string
          BackupPath: string
          WasExisting: bool }

    [<CLIMutable>]
    type InstallRecord =
        { GameId: string
          GameTitle: string
          ExecutablePath: string
          /// The name OptiScaler is loaded under (dxgi.dll, winmm.dll, d3d9.dll...).
          ProxyName: string
          /// "64" / "32".
          Arch: string
          /// What GameAnalyzer read from the executable: dx12 / dx11 / dx9 / vulkan / "".
          Api: string
          InstalledAtUtc: string
          /// The OptiScaler release that went on ("" in records from before versions).
          OptiVersion: string
          Files: InstalledFile[] }

    type InstallOutcome = { Success: bool; Message: string }

    // =====================================================================
    // PATHS
    // =====================================================================
    let dataRoot () =
        let dir =
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "NODIX OptiScaler")

        Directory.CreateDirectory(dir) |> ignore
        dir

    let safeId (game: GameItem) =
        let raw = if String.IsNullOrWhiteSpace(game.AppId) then game.Title else game.AppId
        let cleaned = Regex.Replace(raw, @"[^A-Za-z0-9_\-]", "_")
        if cleaned.Length > 80 then cleaned.Substring(0, 80) else cleaned

    let private recordPath (game: GameItem) =
        let dir = Path.Combine(dataRoot (), "Installs")
        Directory.CreateDirectory(dir) |> ignore
        Path.Combine(dir, safeId game + ".json")

    let private backupRoot (game: GameItem) =
        let dir = Path.Combine(dataRoot (), "Backups", safeId game)
        Directory.CreateDirectory(dir) |> ignore
        dir

    let readRecord (game: GameItem) : InstallRecord option =
        try
            let p = recordPath game

            if File.Exists(p) then
                let options = JsonSerializerOptions()
                options.PropertyNameCaseInsensitive <- true
                let r = JsonSerializer.Deserialize<InstallRecord>(File.ReadAllText(p), options)
                if isNull (box r) then None else Some r
            else
                None
        with _ ->
            None

    /// The blue mark: this app installed OptiScaler here and its proxy is still in place.
    let isInstalled (game: GameItem) =
        match readRecord game with
        | Some r when not (String.IsNullOrWhiteSpace(r.ExecutablePath)) ->
            let dir = Path.GetDirectoryName(r.ExecutablePath)
            File.Exists(Path.Combine(dir, r.ProxyName))
        | _ -> false

    let private canWriteTo (dir: string) =
        try
            if String.IsNullOrWhiteSpace(dir) || not (Directory.Exists(dir)) then
                false
            else
                let probe = Path.Combine(dir, ".nodix-write-test")
                use _ = File.Create(probe, 1, FileOptions.DeleteOnClose)
                true
        with _ ->
            false

    let private shortHash (text: string) =
        use sha = SHA256.Create()
        let bytes = sha.ComputeHash(Encoding.UTF8.GetBytes(text.ToLowerInvariant()))
        BitConverter.ToString(bytes).Replace("-", "").Substring(0, 10).ToLowerInvariant()

    // =====================================================================
    // FILE OPERATIONS (always backed up) - ModInstaller's Tracker
    // =====================================================================
    type private Tracker(backupDir: string, prior: InstalledFile[]) =
        let entries = Dictionary<string, InstalledFile>(StringComparer.OrdinalIgnoreCase)

        do
            if not (isNull (box prior)) then
                for entry in prior do
                    if not (String.IsNullOrWhiteSpace(entry.TargetPath)) then
                        entries.[entry.TargetPath] <- entry

        member _.Entries = entries.Values |> Seq.toArray

        member private _.BackUp(target: string) =
            let backupPath = Path.Combine(backupDir, shortHash target + "_" + Path.GetFileName(target))
            if not (File.Exists(backupPath)) then File.Copy(target, backupPath, false)
            backupPath

        /// Copies a payload file over a target, backing up an original once.
        member this.Copy(source: string, target: string) =
            Directory.CreateDirectory(Path.GetDirectoryName(target)) |> ignore

            if entries.ContainsKey(target) then
                File.Copy(source, target, true)
            else
                let wasExisting = File.Exists(target)
                let backupPath = if wasExisting then this.BackUp(target) else ""
                File.Copy(source, target, true)

                entries.[target] <-
                    { TargetPath = target
                      BackupPath = backupPath
                      WasExisting = wasExisting }

        /// Takes a file away (a stale OptiScaler hook), keeping it restorable.
        member this.Delete(target: string) =
            if File.Exists(target) then
                if not (entries.ContainsKey(target)) then
                    entries.[target] <-
                        { TargetPath = target
                          BackupPath = this.BackUp(target)
                          WasExisting = true }

                File.Delete(target)

    // =====================================================================
    // OPTISCALER SLOTS (setup_windows.bat's menu)
    // =====================================================================
    let optiScalerSlots =
        [| "dxgi.dll"; "winmm.dll"; "version.dll"; "dbghelp.dll"; "d3d12.dll"; "wininet.dll"; "winhttp.dll" |]

    /// True when this file is an OptiScaler proxy: the rename keeps the
    /// original filename in the version resource.
    let isOptiScalerProxy (path: string) =
        try
            File.Exists(path)
            && (let fvi = FileVersionInfo.GetVersionInfo(path)

                not (isNull fvi.OriginalFilename)
                && fvi.OriginalFilename.Equals("OptiScaler.dll", StringComparison.OrdinalIgnoreCase))
        with _ ->
            false

    /// NODIX OptiScaler's own files carry its details (as the app does):
    /// CompanyName "NODIX TECH", ProductName "NODIX OptiScaler" - OptiScaler.dll
    /// under any name, the 32-bit bridges, the 64-bit host.
    let isNodixFile (path: string) =
        try
            File.Exists(path)
            && (let fvi = FileVersionInfo.GetVersionInfo(path)

                not (isNull fvi.CompanyName)
                && fvi.CompanyName.Trim().Equals("NODIX TECH", StringComparison.OrdinalIgnoreCase)
                && not (isNull fvi.ProductName)
                && fvi.ProductName.StartsWith("NODIX OptiScaler", StringComparison.OrdinalIgnoreCase))
        with _ ->
            false

    /// What OptiScaler sits beside a game.
    type OptiPresence =
        | NoOptiScaler
        /// Ours: this app installed it, or a NODIX OptiScaler file is there
        /// (put in by hand, e.g. with the release's setup_windows.bat).
        | Ours
        /// Another OptiScaler (by hand or by another tool): the red mark.
        /// Install replaces it with ours - the stale hooks are taken away first
        /// and backed up, so Uninstall gives the game back exactly as it was.
        | Other

    /// Seen by the details first: a proxy (OptiScaler.dll's original filename,
    /// under any name) or an OptiScaler DLL with NODIX's details is ours, one
    /// without them is another. Then as DLSS 5 MANAGER sees it: OptiScaler.ini,
    /// .asi or nvngx.ini with no NODIX file beside them is another's.
    let detect (game: GameItem) : OptiPresence =
        try
            if isInstalled game then
                Ours
            else
                let exe = GameOptions.executableFor game

                if String.IsNullOrWhiteSpace(exe) || not (Directory.Exists(Path.GetDirectoryName(exe))) then
                    NoOptiScaler
                else
                    let dir = Path.GetDirectoryName(exe)

                    let candidates =
                        Seq.concat
                            [ Array.append optiScalerSlots [| "d3d9.dll"; "OptiScaler.dll" |]
                              |> Seq.map (fun n -> Path.Combine(dir, n))
                              Directory.GetFiles(dir, "*optiscaler*.dll", SearchOption.TopDirectoryOnly) :> seq<string> ]
                        |> Seq.distinctBy (fun p -> p.ToLowerInvariant())
                        |> Seq.filter File.Exists
                        |> Seq.toArray

                    let ours = candidates |> Array.exists isNodixFile

                    let othersDll =
                        candidates
                        |> Array.exists (fun p ->
                            not (isNodixFile p)
                            && (isOptiScalerProxy p || Path.GetFileName(p).ToLowerInvariant().Contains("optiscaler")))

                    let traces =
                        [| "OptiScaler.ini"; "OptiScaler.asi"; "nvngx.ini" |]
                        |> Array.exists (fun n -> File.Exists(Path.Combine(dir, n)))

                    if othersDll then Other
                    elif ours then Ours
                    elif traces then Other
                    else NoOptiScaler
        with _ ->
            NoOptiScaler

    /// The red mark (see OptiPresence.Other).
    let hasOtherOptiScaler (game: GameItem) = (detect game = Other)

    let private sameBytes (a: string) (b: string) =
        try
            let fa = FileInfo(a)
            let fb = FileInfo(b)
            fa.Exists && fb.Exists && fa.Length = fb.Length && File.ReadAllBytes(a).AsSpan().SequenceEqual(File.ReadAllBytes(b))
        with _ ->
            false

    /// The 64-bit proxy name: d3d9.dll for DX9, winmm.dll for Vulkan (the
    /// setup's own advice), dxgi.dll for everything else. A name the game
    /// already uses for a file of its own moves down the setup's list.
    let private pickSlot (exeDir: string) (api: string) =
        let order =
            match api with
            | "dx9" -> Array.append [| "d3d9.dll" |] optiScalerSlots
            | "vulkan" -> Array.append [| "winmm.dll" |] (optiScalerSlots |> Array.filter (fun n -> n <> "winmm.dll"))
            | _ -> optiScalerSlots

        order
        |> Array.tryFind (fun n -> not (File.Exists(Path.Combine(exeDir, n))))
        |> Option.defaultValue order.[0]

    /// Files of the release that never go into a game folder.
    let private skippedFiles = [| "setup_windows.bat"; "setup_linux.sh"; "OptiScaler.dll" |]

    let private copyPayload (tracker: Tracker) (sourceDir: string) (targetDir: string) (keepIni: bool) : int =
        let mutable count = 0
        let skip = HashSet<string>(skippedFiles, StringComparer.OrdinalIgnoreCase)

        for src in Directory.GetFiles(sourceDir, "*", SearchOption.AllDirectories) do
            let relative = src.Substring(sourceDir.Length).TrimStart('\\', '/')
            let topLevel = not (relative.Contains('\\') || relative.Contains('/'))
            // Logs a test run left inside the release are not part of it.
            let isLog = relative.EndsWith(".log", StringComparison.OrdinalIgnoreCase)

            // Manual "keep my OptiScaler.ini": the one beside the game stays.
            let keptIni =
                keepIni && topLevel
                && relative.Equals("OptiScaler.ini", StringComparison.OrdinalIgnoreCase)
                && File.Exists(Path.Combine(targetDir, relative))

            if not (topLevel && skip.Contains(relative)) && not isLog && not keptIni then
                tracker.Copy(src, Path.Combine(targetDir, relative))
                count <- count + 1

        count
    // =====================================================================
    // INI EDITS (one key, every other line kept as it is) - ModInstaller's
    // =====================================================================
    let private iniRange (lines: ResizeArray<string>) (section: string) : int * int =
        let isHeader (l: string) = l.TrimStart().StartsWith("[")
        let header = "[" + section + "]"
        let mutable s = -1
        let mutable i = 0

        while s < 0 && i < lines.Count do
            if lines.[i].Trim().Equals(header, StringComparison.OrdinalIgnoreCase) then s <- i + 1
            i <- i + 1

        if s < 0 then
            (-1, -1)
        else
            let mutable e = s
            while e < lines.Count && not (isHeader lines.[e]) do
                e <- e + 1
            (s, e)

    let private keyOf (line: string) =
        let eq = line.IndexOf('=')
        if eq > 0 && not (line.TrimStart().StartsWith(";")) then line.Substring(0, eq).Trim() else ""

    let private writeIni (path: string) (section: string) (key: string) (value: string) =
        let lines = ResizeArray<string>(if File.Exists(path) then File.ReadAllLines(path) else [||])
        let entry = key + "=" + value
        let (s, e) = iniRange lines section

        if s < 0 then
            if lines.Count > 0 && lines.[lines.Count - 1].Trim() <> "" then lines.Add("")
            lines.Add("[" + section + "]")
            lines.Add(entry)
        else
            let found =
                seq { s .. e - 1 }
                |> Seq.tryFind (fun i -> (keyOf lines.[i]).Equals(key, StringComparison.OrdinalIgnoreCase))

            match found with
            | Some i -> lines.[i] <- entry
            | None -> lines.Insert(s, entry)

        File.WriteAllLines(path, lines)

    /// The key that opens OptiScaler's menu, in the OptiScaler.ini beside the
    /// game. Only that line changes; whatever the player set in the menu stays.
    let private writeMenuKey (exeDir: string) (menuKey: string) =
        let ini = Path.Combine(exeDir, "OptiScaler.ini")

        if File.Exists(ini) then
            try writeIni ini "Menu" "ShortcutKey" (GameOptions.menuKeyCode menuKey) with _ -> ()

    /// Customize -> menu key on a game that already has OptiScaler: written
    /// straight away, no re-install.
    let applyMenuKey (game: GameItem) (menuKey: string) =
        match readRecord game with
        | Some r when not (String.IsNullOrWhiteSpace(r.ExecutablePath)) ->
            writeMenuKey (Path.GetDirectoryName(r.ExecutablePath)) menuKey
        | _ -> ()

    /// The same record beside the executable: what removal falls back on when
    /// the AppData copy is gone (DLSS 5 MANAGER's installRecordName).
    let installRecordName = "nodix-optiscaler-install.json"

    let private writeRecord (game: GameItem) (record: InstallRecord) =
        let options = JsonSerializerOptions()
        options.WriteIndented <- true
        let json = JsonSerializer.Serialize(record, options)
        File.WriteAllText(recordPath game, json)

        try File.WriteAllText(Path.Combine(Path.GetDirectoryName(record.ExecutablePath), installRecordName), json)
        with _ -> ()

    // =====================================================================
    // INSTALL
    // =====================================================================
    /// The install as it will run, so the Customize sheet shows the same
    /// answers the installer will use: (executable, arch, api, anti-cheat).
    let plan (game: GameItem) : string * string * string * string =
        let o = GameOptions.load game
        let exePath = GameOptions.executableFor game

        let a =
            if String.IsNullOrWhiteSpace(exePath) || not (File.Exists(exePath)) then None
            else Some(AnalysisStore.getOrAnalyze game exePath)

        let arch =
            if o.Arch <> "" then o.Arch
            else match a with Some x when x.Arch <> "" -> x.Arch | _ -> "64"

        let api =
            if o.Api <> "" then o.Api
            else match a with Some x -> x.Api | None -> ""

        let antiCheat = match a with Some x -> x.AntiCheat | None -> ""
        (exePath, arch, api, antiCheat)

    let install (game: GameItem) (report: string -> unit) : InstallOutcome =
        try
            let options = GameOptions.load game
            let (exePath, arch, api, _) = plan game

            // The OptiScaler version picked in Customize, else the newest release:
            // downloaded from GitHub the first time, from its folder after that.
            let tagOpt = Releases.resolveOptiTag options.OptiVersion

            let payloadResult =
                match tagOpt with
                | None -> Error "No OptiScaler release is known yet. Connect to the internet and try again."
                | Some tag -> Releases.ensurePayload tag report

            match payloadResult with
            | Error message -> { Success = false; Message = message }
            | Ok payload ->

            if String.IsNullOrWhiteSpace(exePath) || not (File.Exists(exePath)) then
                { Success = false
                  Message = "The game's executable was not found. Pick it in Customize." }
            else

            let exeDir = Path.GetDirectoryName(exePath)

            if not (canWriteTo exeDir) then
                { Success = false
                  Message = "Windows will not let the app write to this game's folder. Run NODIX OptiScaler as administrator and try again." }
            else

            let prior =
                match readRecord game with
                | Some r when not (isNull (box r.Files)) -> r.Files
                | _ -> [||]

            let tracker = Tracker(backupRoot game, prior)

            // Stale hooks: an OptiScaler proxy under any other name, and the
            // old pre-0.9 files, so the game cannot end up hooked twice.
            report "Clearing previous OptiScaler hooks..."

            for name in Array.append optiScalerSlots [| "d3d9.dll" |] do
                let p = Path.Combine(exeDir, name)
                if isOptiScalerProxy p then tracker.Delete(p)

            for name in [| "OptiScaler.asi"; "Remove OptiScaler.bat"; "Remove_OptiScaler.bat" |] do
                let p = Path.Combine(exeDir, name)
                if File.Exists(p) then tracker.Delete(p)

            report "Copying OptiScaler files..."
            let copied = copyPayload tracker payload exeDir (options.KeepIni = "true")
            let optiDll = Path.Combine(payload, "OptiScaler.dll")

            let proxyName =
                if arch = "32" then
                    // 32-bit: OptiScaler.dll stays as it is for NODIX\NODIX_Host64.exe,
                    // and the game gets both bridges (setup_windows.bat, r139).
                    report "Installing the 32-bit bridges..."
                    tracker.Copy(optiDll, Path.Combine(exeDir, "OptiScaler.dll"))

                    let dxgiBridge = Path.Combine(payload, "NODIX", "dxgi_x86.dll")
                    let d3d9Bridge = Path.Combine(payload, "NODIX", "d3d9_x86.dll")

                    let primary, secondary =
                        if api = "dx9" then ("d3d9.dll", d3d9Bridge), ("dxgi.dll", dxgiBridge)
                        else ("dxgi.dll", dxgiBridge), ("d3d9.dll", d3d9Bridge)

                    tracker.Copy(snd primary, Path.Combine(exeDir, fst primary))

                    // The other bridge only where the name is free or already ours.
                    let secondTarget = Path.Combine(exeDir, fst secondary)

                    if File.Exists(snd secondary)
                       && (not (File.Exists(secondTarget)) || sameBytes secondTarget (snd secondary)) then
                        tracker.Copy(snd secondary, secondTarget)

                    fst primary
                else
                    // A name picked in Customize is used as it is (a game file
                    // already there is backed up first); Auto walks the list.
                    let slot = if options.DllName <> "" then options.DllName else pickSlot exeDir api
                    report (sprintf "Hooking OptiScaler as %s..." slot)
                    tracker.Copy(optiDll, Path.Combine(exeDir, slot))
                    slot

            // The user's own files (Manual): beside the executable, tracked
            // like the rest, so removal takes them away or puts back what they replaced.
            let extras = options.ExtraFiles |> Array.filter File.Exists

            if extras.Length > 0 then
                report (sprintf "Adding %d file(s) of your own..." extras.Length)

                for src in extras do
                    tracker.Copy(src, Path.Combine(exeDir, Path.GetFileName(src)))

            if options.MenuKey <> "" then
                report "Setting the menu key..."
                writeMenuKey exeDir options.MenuKey

            // Manual: the OptiScaler settings picked before the first launch.
            let ini = Path.Combine(exeDir, "OptiScaler.ini")

            if File.Exists(ini) then
                let set section key value =
                    try writeIni ini section key value with _ -> ()

                // The Log switch (HELP): off by default, so OptiScaler writes no
                // log beside the game unless the user asked for one.
                set "Log" "LogToFile" (if AppLog.isEnabled () then "true" else "false")

                if options.Upscaler <> "" then
                    // Each API names the same upscaler its own way (the ini's own lists).
                    let key, value =
                        match api, options.Upscaler with
                        | "dx11", "dlss" -> "Dx11Upscaler", "dlss"
                        | "dx11", "fsr" -> "Dx11Upscaler", "ffx_12"
                        | "dx11", _ -> "Dx11Upscaler", "xess_12"
                        | "vulkan", "dlss" -> "VulkanUpscaler", "dlss"
                        | "vulkan", "fsr" -> "VulkanUpscaler", "ffx_12"
                        | "vulkan", _ -> "VulkanUpscaler", "xess"
                        | _, "dlss" -> "Dx12Upscaler", "dlss"
                        | _, "fsr" -> "Dx12Upscaler", "ffx"
                        | _ -> "Dx12Upscaler", "xess"

                    set "Upscalers" key value

                match options.FgEngine with
                | "" -> ()
                | "off" -> set "FrameGen" "Enabled" "false"
                | engine ->
                    set "FrameGen" "Enabled" "true"
                    set "FrameGen" "FGOutput" "supermotion"
                    set "SuperMotion" "Engine" engine

                if options.FgMultiplier <> "" then set "SuperMotion" "Multiplier" options.FgMultiplier
                if options.Spoofing <> "" then set "Spoofing" "Dxgi" options.Spoofing
                if options.FpsLimit <> "" then set "Framerate" "FramerateLimit" options.FpsLimit
                if options.LoadReshade <> "" then set "Plugins" "LoadReshade" options.LoadReshade
                if options.LoadAsi <> "" then set "Plugins" "LoadAsiPlugins" options.LoadAsi

            report "Writing restore point..."

            writeRecord
                game
                { GameId = safeId game
                  GameTitle = game.Title
                  ExecutablePath = exePath
                  ProxyName = proxyName
                  Arch = arch
                  Api = api
                  InstalledAtUtc = DateTime.UtcNow.ToString("o")
                  OptiVersion = (defaultArg tagOpt "")
                  Files = tracker.Entries }

            { Success = true
              Message =
                sprintf
                    "OptiScaler %s installed (%s-bit%s) as %s - %d file(s)."
                    (defaultArg tagOpt "")
                    arch
                    (if api = "" then "" else ", " + api.ToUpperInvariant())
                    proxyName
                    (copied + 1) }
        with ex ->
            { Success = false; Message = "Install failed: " + ex.Message }

    // =====================================================================
    // INSTALLED GAMES (the Log switch, the log sender)
    // =====================================================================
    /// Every install record this app keeps, newest first.
    let installedRecords () : InstallRecord list =
        try
            let dir = Path.Combine(dataRoot (), "Installs")

            if not (Directory.Exists(dir)) then
                []
            else
                let options = JsonSerializerOptions(PropertyNameCaseInsensitive = true)

                [ for f in Directory.GetFiles(dir, "*.json") do
                      try
                          let r = JsonSerializer.Deserialize<InstallRecord>(File.ReadAllText(f), options)

                          if not (isNull (box r)) && not (String.IsNullOrWhiteSpace(r.ExecutablePath)) then
                              yield r
                      with _ ->
                          () ]
                |> List.sortByDescending (fun r -> r.InstalledAtUtc)
        with _ ->
            []

    /// The Log switch reaches the games already installed: one line in each
    /// OptiScaler.ini, nothing else changes.
    let applyLogSetting (enabled: bool) =
        for r in installedRecords () do
            try
                let ini = Path.Combine(Path.GetDirectoryName(r.ExecutablePath), "OptiScaler.ini")
                if File.Exists(ini) then writeIni ini "Log" "LogToFile" (if enabled then "true" else "false")
            with _ ->
                ()

    // =====================================================================
    // UNINSTALL
    // =====================================================================
    /// The record of this install: AppData first, then the copy beside the
    /// executable the scan or the Customize sheet points at.
    let private findRecord (game: GameItem) : InstallRecord option =
        match readRecord game with
        | Some r -> Some r
        | None ->
            try
                let exe = GameOptions.executableFor game

                if String.IsNullOrWhiteSpace(exe) then
                    None
                else
                    let p = Path.Combine(Path.GetDirectoryName(exe), installRecordName)

                    if File.Exists(p) then
                        let options = JsonSerializerOptions()
                        options.PropertyNameCaseInsensitive <- true
                        let r = JsonSerializer.Deserialize<InstallRecord>(File.ReadAllText(p), options)
                        if isNull (box r) then None else Some r
                    else
                        None
            with _ ->
                None

    /// Puts the game folder back as it was: every file the install wrote is
    /// removed, every original it replaced comes back from its backup, and the
    /// folders it created are taken away once empty.
    let uninstall (game: GameItem) (report: string -> unit) : InstallOutcome =
        try
            match findRecord game with
            | None ->
                { Success = false
                  Message = "No install record was found for this game." }
            | Some r ->
                let exeDir = Path.GetDirectoryName(r.ExecutablePath)
                let files = if isNull (box r.Files) then [||] else r.Files
                let failed = ResizeArray<string>()
                let touchedDirs = HashSet<string>(StringComparer.OrdinalIgnoreCase)

                report "Removing OptiScaler files..."

                for f in files do
                    if not (String.IsNullOrWhiteSpace(f.TargetPath)) then
                        try
                            if f.WasExisting && not (String.IsNullOrWhiteSpace(f.BackupPath)) && File.Exists(f.BackupPath) then
                                Directory.CreateDirectory(Path.GetDirectoryName(f.TargetPath)) |> ignore
                                File.Copy(f.BackupPath, f.TargetPath, true)
                            elif File.Exists(f.TargetPath) then
                                File.Delete(f.TargetPath)

                            touchedDirs.Add(Path.GetDirectoryName(f.TargetPath)) |> ignore
                        with _ ->
                            failed.Add(Path.GetFileName(f.TargetPath))

                // The log OptiScaler wrote while the game ran is not one of the
                // install's files, so it would stay behind: it goes too.
                // Only a log made after the install: one that was already there
                // (another OptiScaler's) is not ours to take.
                if failed.Count = 0 then
                    let since =
                        match DateTime.TryParse(r.InstalledAtUtc, Globalization.CultureInfo.InvariantCulture, Globalization.DateTimeStyles.RoundtripKind) with
                        | true, t -> t.ToUniversalTime()
                        | _ -> DateTime.MaxValue

                    for log in Directory.GetFiles(exeDir, "OptiScaler*.log", SearchOption.TopDirectoryOnly) do
                        let tracked = files |> Array.exists (fun f -> String.Equals(f.TargetPath, log, StringComparison.OrdinalIgnoreCase))

                        if not tracked && File.GetCreationTimeUtc(log) >= since.AddSeconds(-2.0) then
                            try File.Delete(log) with _ -> ()

                // Empty folders the install made, deepest first, never the game's own.
                report "Tidying folders..."

                let isUnderGame (d: string) =
                    d.Length > exeDir.Length
                    && d.StartsWith(exeDir.TrimEnd('\\') + "\\", StringComparison.OrdinalIgnoreCase)

                let dirs =
                    touchedDirs
                    |> Seq.collect (fun d ->
                        let chain = ResizeArray<string>()
                        let mutable cur = d

                        while not (isNull cur) && isUnderGame cur do
                            chain.Add(cur)
                            cur <- Path.GetDirectoryName(cur)

                        chain)
                    |> Seq.distinct
                    |> Seq.sortByDescending (fun d -> d.Length)

                for d in dirs do
                    try
                        if Directory.Exists(d) && Directory.GetFileSystemEntries(d).Length = 0 then Directory.Delete(d)
                    with _ ->
                        ()

                if failed.Count > 0 then
                    { Success = false
                      Message =
                        sprintf
                            "%d file(s) could not be removed (is the game running?): %s"
                            failed.Count
                            (String.Join(", ", failed |> Seq.truncate 4)) }
                else
                    try File.Delete(Path.Combine(exeDir, installRecordName)) with _ -> ()
                    try File.Delete(recordPath game) with _ -> ()
                    try Directory.Delete(backupRoot game, true) with _ -> ()

                    { Success = true
                      Message = "OptiScaler removed, the game's own files are back." }
        with ex ->
            { Success = false; Message = "Uninstall failed: " + ex.Message }
