namespace NODIX_OPTICSALER.Services

open System
open System.IO
open System.Text.Json
open System.Text.RegularExpressions
open NODIX_OPTICSALER.Models

/// What the Customize sheet sets for one game. Kept in its own file per game
/// (never in the library cache), so a re-scan, which rebuilds every game record
/// from disk, can never lose it. "" everywhere means Auto.
module GameOptions =

    [<CLIMutable>]
    type Options =
        { /// The executable to install on, when the one the scan picked is wrong.
          ExecutablePath: string
          /// "" (Auto) / dx12 / dx11 / dx9 / vulkan.
          Api: string
          /// "" (Auto) / 64 / 32.
          Arch: string
          /// "" (Auto) or the proxy name, e.g. winmm.dll. 64-bit only.
          DllName: string
          /// "" (Auto) or a key from `menuKeys`.
          MenuKey: string
          /// Files of the user's own (an add-on, a config...) that go beside
          /// the executable with every install. Manual section only.
          ExtraFiles: string[]
          // ---- Manual: OptiScaler.ini settings written at install ("" = as shipped) ----
          /// "" / dlss / fsr / xess - written to the game's API's upscaler key.
          Upscaler: string
          /// "" / off / 4 (DLSS MFG) / 5 (XeSS MFG) / 6 (FSR MFG) / 0 (SMFG).
          FgEngine: string
          /// "" / 2..6.
          FgMultiplier: string
          /// "" / true / false - [Spoofing] Dxgi.
          Spoofing: string
          /// "" / a frame rate - [Framerate] FramerateLimit.
          FpsLimit: string
          /// "" / true - [Plugins] LoadReshade / LoadAsiPlugins.
          LoadReshade: string
          LoadAsi: string
          /// "true": a reinstall keeps the OptiScaler.ini already beside the game.
          KeepIni: string
          /// "" (the newest release) or a release tag of OptiScaler.
          OptiVersion: string }

    let empty =
        { ExecutablePath = ""
          Api = ""
          Arch = ""
          DllName = ""
          MenuKey = ""
          ExtraFiles = [||]
          Upscaler = ""
          FgEngine = ""
          FgMultiplier = ""
          Spoofing = ""
          FpsLimit = ""
          LoadReshade = ""
          LoadAsi = ""
          KeepIni = ""
          OptiVersion = "" }

    /// The names OptiScaler can be loaded under (setup_windows.bat's menu).
    let dllNames =
        [| "dxgi.dll"; "winmm.dll"; "version.dll"; "dbghelp.dll"; "d3d12.dll"; "wininet.dll"; "winhttp.dll" |]

    /// The keys offered for opening OptiScaler's menu ([Menu] ShortcutKey).
    /// Auto is OptiScaler's own default, Insert.
    let menuKeys =
        [| "Insert"; "Home"; "End"; "Delete"; "Page Up"; "Page Down"; "F5"; "F6"; "F7"; "F8"; "F11"; "Backspace" |]

    /// What goes on the right of ShortcutKey=.
    let menuKeyCode (name: string) =
        match name with
        | "Insert" -> "0x2D"
        | "Home" -> "0x24"
        | "End" -> "0x23"
        | "Delete" -> "0x2E"
        | "Page Up" -> "0x21"
        | "Page Down" -> "0x22"
        | "F5" -> "0x74"
        | "F6" -> "0x75"
        | "F7" -> "0x76"
        | "F8" -> "0x77"
        | "F11" -> "0x7A"
        | "Backspace" -> "0x08"
        | _ -> "auto"

    let private folder () =
        let dir =
            Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                "NODIX OptiScaler",
                "Options"
            )

        Directory.CreateDirectory(dir) |> ignore
        dir

    let private fileOf (game: GameItem) =
        let raw = if String.IsNullOrWhiteSpace(game.AppId) then game.Title else game.AppId
        Path.Combine(folder (), Regex.Replace(raw, @"[^A-Za-z0-9_\-]", "_") + ".json")

    let private clean (s: string) = if isNull s then "" else s.Trim()

    let load (game: GameItem) : Options =
        try
            let p = fileOf game

            if File.Exists(p) then
                let options = JsonSerializerOptions()
                options.PropertyNameCaseInsensitive <- true
                let o = JsonSerializer.Deserialize<Options>(File.ReadAllText(p), options)

                if isNull (box o) then
                    empty
                else
                    { ExecutablePath = clean o.ExecutablePath
                      Api = clean o.Api
                      Arch = clean o.Arch
                      DllName = clean o.DllName
                      MenuKey = clean o.MenuKey
                      ExtraFiles =
                        if isNull o.ExtraFiles then [||]
                        else o.ExtraFiles |> Array.filter (fun f -> not (String.IsNullOrWhiteSpace(f)))
                      Upscaler = clean o.Upscaler
                      FgEngine = clean o.FgEngine
                      FgMultiplier = clean o.FgMultiplier
                      Spoofing = clean o.Spoofing
                      FpsLimit = clean o.FpsLimit
                      LoadReshade = clean o.LoadReshade
                      LoadAsi = clean o.LoadAsi
                      KeepIni = clean o.KeepIni
                      OptiVersion = clean o.OptiVersion }
            else
                empty
        with _ ->
            empty

    let save (game: GameItem) (o: Options) =
        try
            let p = fileOf game

            if o = empty then
                if File.Exists(p) then File.Delete(p)
            else
                let options = JsonSerializerOptions()
                options.WriteIndented <- true
                File.WriteAllText(p, JsonSerializer.Serialize(o, options))
        with _ ->
            ()

    /// The executable an install goes on: the user's pick while it still
    /// exists, else the one the scan found.
    let executableFor (game: GameItem) =
        let o = load game

        if o.ExecutablePath <> "" && File.Exists(o.ExecutablePath) then o.ExecutablePath
        else game.TargetExecutablePath
