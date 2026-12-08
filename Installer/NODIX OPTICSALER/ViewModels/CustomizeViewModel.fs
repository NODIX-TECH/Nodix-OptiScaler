namespace NODIX_OPTICSALER.ViewModels

open System
open System.Collections.ObjectModel
open System.Diagnostics
open System.IO
open System.Threading.Tasks
open Avalonia.Threading
open CommunityToolkit.Mvvm.Input
open NODIX_OPTICSALER.Services

/// The Customize sheet for one game. Every choice is saved the moment it is
/// made (GameOptions); the menu key also goes straight into an installed
/// OptiScaler.ini. The executable, API, architecture and DLL name are what an
/// install is built from, so on an installed game they ask for a reinstall.
/// One of the user's own files on the Manual sheet.
type ExtraFileItem(path: string, remove: ExtraFileItem -> unit) as this =
    member _.Path = path
    member _.Name = Path.GetFileName(path)
    member _.RemoveCommand = RelayCommand(fun () -> remove this)

/// `manual`: opened from the Manual section - the user's own files can be added,
/// and Install goes through the choices here (there is no one-press install).
type CustomizeViewModel(card: GameCardViewModel, manual: bool, close: unit -> unit) as this =
    inherit ViewModelBase()

    let game = card.Game
    let mutable options = GameOptions.load game

    let apiKeys = [| ""; "dx12"; "dx11"; "dx9"; "vulkan" |]
    let archKeys = [| ""; "64"; "32" |]
    let dllKeys = Array.append [| "" |] GameOptions.dllNames
    let keyKeys = Array.append [| "" |] GameOptions.menuKeys

    let mutable detectedArch = ""
    let mutable detectedApi = ""
    let mutable antiCheat = ""
    let mutable reShade = false
    let mutable isReading = true
    let mutable needsReinstall = false
    let extras = ObservableCollection<ExtraFileItem>()

    // A version downloaded or removed anywhere (an install, Downloads) shows
    // here at once; the sheet stops listening when it closes.
    let mutable optiChoices = Releases.optiChoices ()

    let onPayloads =
        Handler<unit>(fun _ () ->
            Dispatcher.UIThread.Post(fun () ->
                let keep = options.OptiVersion
                optiChoices <- Releases.optiChoices ()
                this.RaisePropertyChanged("OptiVersionItems")
                this.RaisePropertyChanged("OptiVersionIndex")
                ignore keep))

    do Releases.payloadsChanged.Publish.AddHandler(onPayloads)

    let close () =
        Releases.payloadsChanged.Publish.RemoveHandler(onPayloads)
        close ()

    let indexOf (keys: string[]) (value: string) =
        keys |> Array.tryFindIndex (fun k -> k.Equals(value, StringComparison.OrdinalIgnoreCase)) |> Option.defaultValue 0

    let apiName (key: string) =
        match key with
        | "dx12" -> "DX12"
        | "dx11" -> "DX11"
        | "dx9" -> "DX9"
        | "vulkan" -> "Vulkan"
        | "opengl" -> "OpenGL"
        | _ -> "unknown"

    /// Reads (or takes from the store) what the executable is, off the UI thread.
    let readExecutable () =
        isReading <- true
        this.RaisePropertyChanged("IsReading")
        let exe = GameOptions.executableFor game

        Task.Run(fun () ->
            let a =
                if String.IsNullOrWhiteSpace(exe) || not (File.Exists(exe)) then None
                else (try Some(AnalysisStore.getOrAnalyze game exe) with _ -> None)

            Dispatcher.UIThread.Post(fun () ->
                match a with
                | Some x ->
                    detectedArch <- x.Arch
                    detectedApi <- x.Api
                    antiCheat <- x.AntiCheat
                    reShade <- x.ReShadeInstalled
                | None ->
                    detectedArch <- ""
                    detectedApi <- ""
                    antiCheat <- ""
                    reShade <- false

                isReading <- false

                for p in
                    [ "IsReading"; "DetectedText"; "AntiCheatText"; "HasAntiCheat"
                      "ReShadeText"; "HasReShade"; "ExecutablePath"; "IsDllNameEnabled" ] do
                    this.RaisePropertyChanged(p)))
        |> ignore

    let persist (o: GameOptions.Options) (buildChange: bool) =
        options <- o
        GameOptions.save game o

        if buildChange && card.IsInstalled then
            needsReinstall <- true
            this.RaisePropertyChanged("NeedsReinstall")

    let installCommand =
        RelayCommand(fun () ->
            needsReinstall <- false
            this.RaisePropertyChanged("NeedsReinstall")
            close ()
            // The sheet already showed the anti-cheat warning.
            card.InstallNow())

    let uninstallCommand =
        RelayCommand(fun () ->
            close ()
            card.Uninstall())

    let closeCommand = RelayCommand(fun () -> close ())

    let upscalerKeys = [| ""; "dlss"; "fsr"; "xess" |]
    let fgKeys = [| ""; "off"; "4"; "5"; "6"; "0" |]
    let multKeys = [| ""; "2"; "3"; "4"; "5"; "6" |]
    let spoofKeys = [| ""; "true"; "false" |]
    let fpsKeys = [| ""; "30"; "60"; "90"; "120"; "144"; "165"; "240" |]

    let exeDir () =
        let exe = GameOptions.executableFor game
        if String.IsNullOrWhiteSpace(exe) then game.InstallDirectory else Path.GetDirectoryName(exe)

    let hasIni () =
        try File.Exists(Path.Combine(exeDir (), "OptiScaler.ini")) with _ -> false

    let shell (target: string) =
        try Process.Start(ProcessStartInfo(target, UseShellExecute = true)) |> ignore with _ -> ()

    let openFolderCommand = RelayCommand(fun () -> shell (exeDir ()))
    let openIniCommand = RelayCommand(fun () -> shell (Path.Combine(exeDir (), "OptiScaler.ini")))

    /// Steam games through Steam (the overlay and DRM need it), the rest by
    /// their executable, started in its own folder.
    let launchCommand =
        RelayCommand(fun () ->
            if game.AppId.StartsWith("steam_", StringComparison.OrdinalIgnoreCase) then
                shell ("steam://rungameid/" + game.AppId.Substring(6))
            else
                let exe = GameOptions.executableFor game

                if File.Exists(exe) then
                    try
                        Process.Start(ProcessStartInfo(exe, UseShellExecute = true, WorkingDirectory = Path.GetDirectoryName(exe)))
                        |> ignore
                    with _ ->
                        ())

    let rec fillExtras () =
        extras.Clear()

        for f in options.ExtraFiles do
            extras.Add(
                ExtraFileItem(
                    f,
                    fun item ->
                        persist { options with ExtraFiles = options.ExtraFiles |> Array.filter (fun x -> x <> item.Path) } true
                        fillExtras ()
                )
            )

        this.RaisePropertyChanged("HasExtras")

    do
        readExecutable ()
        fillExtras ()

    member _.Title = card.Title
    member _.IsManual = manual
    /// Manual has a second column (OptiScaler settings), so it is wider.
    member _.SheetWidth = if manual then 1010.0 else 600.0
    member _.Heading = if manual then "Manual install" else "Customize"

    // ---------------- the user's own files (Manual) ----------------
    member _.Extras = extras
    member _.HasExtras = extras.Count > 0

    /// From the view's file picker. A file with the name of one already in the
    /// list replaces it: both would land on the same name beside the game.
    member this.AddExtraFiles(paths: string seq) =
        let incoming = paths |> Seq.filter File.Exists |> Seq.toArray

        if incoming.Length > 0 then
            let names = incoming |> Array.map (fun p -> Path.GetFileName(p).ToLowerInvariant()) |> Set.ofArray

            let kept =
                options.ExtraFiles
                |> Array.filter (fun f -> not (names.Contains(Path.GetFileName(f).ToLowerInvariant())))

            persist { options with ExtraFiles = Array.append kept incoming } true
            fillExtras ()
    member _.Card = card

    member _.IsInstalled = card.IsInstalled
    member _.InstallText =
        match manual, card.IsInstalled with
        | true, true -> "Reinstall with these settings"
        | true, false -> "Install with these settings"
        | false, true -> "Reinstall"
        | false, false -> "Install"
    member _.NeedsReinstall = needsReinstall
    member _.IsReading = isReading

    // ---------------- executable ----------------
    member _.ExecutablePath =
        let exe = GameOptions.executableFor game
        if String.IsNullOrWhiteSpace(exe) then "Not found - pick the game's executable" else exe

    member _.IsCustomExecutable = options.ExecutablePath <> ""

    /// From the view's file picker.
    member this.SetExecutable(path: string) =
        if not (String.IsNullOrWhiteSpace(path)) && File.Exists(path) then
            let same = String.Equals(path, game.TargetExecutablePath, StringComparison.OrdinalIgnoreCase)
            persist { options with ExecutablePath = (if same then "" else path) } true
            this.RaisePropertyChanged("IsCustomExecutable")
            readExecutable ()

    member this.ResetExecutable() =
        if options.ExecutablePath <> "" then
            persist { options with ExecutablePath = "" } true
            this.RaisePropertyChanged("IsCustomExecutable")
            readExecutable ()

    member _.DetectedText =
        if isReading then
            "Reading the executable..."
        else
            let arch = if detectedArch = "" then "unknown" else detectedArch + "-bit"
            sprintf "Detected: %s · %s" arch (apiName detectedApi)

    member _.HasAntiCheat = antiCheat <> ""

    member _.AntiCheatText =
        if antiCheat = "" then ""
        else sprintf "%s found. OptiScaler's DLLs can get you banned in online play." antiCheat

    member _.HasReShade = reShade

    member _.ReShadeText =
        if reShade then "ReShade is already in this folder: OptiScaler takes another DLL name." else ""

    // ---------------- graphics API ----------------
    /// Fixed lists: replacing a ComboBox's items after the read cleared its
    /// selection. What Auto found is on the Detected line above.
    member _.ApiItems = [| "Auto"; "DX12"; "DX11"; "DX9"; "Vulkan" |]

    member this.ApiIndex
        with get () = indexOf apiKeys options.Api
        and set (value: int) =
            if value >= 0 && value < apiKeys.Length && apiKeys.[value] <> options.Api then
                persist { options with Api = apiKeys.[value] } true
                this.RaisePropertyChanged("ApiIndex")

    // ---------------- architecture ----------------
    member _.ArchItems = [| "Auto"; "64-bit"; "32-bit" |]

    member this.ArchIndex
        with get () = indexOf archKeys options.Arch
        and set (value: int) =
            if value >= 0 && value < archKeys.Length && archKeys.[value] <> options.Arch then
                persist { options with Arch = archKeys.[value] } true
                this.RaisePropertyChanged("ArchIndex")
                this.RaisePropertyChanged("IsDllNameEnabled")

    // ---------------- DLL name ----------------
    member _.DllItems = Array.append [| "Auto" |] GameOptions.dllNames

    /// A 32-bit game gets NODIX's bridges under fixed names.
    member _.IsDllNameEnabled =
        let arch = if options.Arch <> "" then options.Arch else detectedArch
        arch <> "32"

    member this.DllIndex
        with get () = indexOf dllKeys options.DllName
        and set (value: int) =
            if value >= 0 && value < dllKeys.Length && dllKeys.[value] <> options.DllName then
                persist { options with DllName = dllKeys.[value] } true
                this.RaisePropertyChanged("DllIndex")

    // ---------------- menu key ----------------
    member _.KeyItems = Array.append [| "Auto (Insert)" |] GameOptions.menuKeys

    member this.KeyIndex
        with get () = indexOf keyKeys options.MenuKey
        and set (value: int) =
            if value >= 0 && value < keyKeys.Length && keyKeys.[value] <> options.MenuKey then
                persist { options with MenuKey = keyKeys.[value] } false
                // Installed: the new key is in the game's OptiScaler.ini at once.
                if card.IsInstalled then OptiInstaller.applyMenuKey game keyKeys.[value]
                this.RaisePropertyChanged("KeyIndex")

    // ---------------- Manual: OptiScaler settings written at install ----------------
    member _.UpscalerItems = [| "Auto"; "DLSS"; "FSR"; "XeSS" |]
    member this.UpscalerIndex
        with get () = indexOf upscalerKeys options.Upscaler
        and set (v: int) = this.SetChoice(upscalerKeys, v, options.Upscaler, (fun k -> { options with Upscaler = k }), "UpscalerIndex")

    member _.FgItems = [| "Auto"; "Off"; "DLSS MFG"; "XeSS MFG"; "FSR MFG"; "SMFG (any GPU)" |]
    member this.FgIndex
        with get () = indexOf fgKeys options.FgEngine
        and set (v: int) = this.SetChoice(fgKeys, v, options.FgEngine, (fun k -> { options with FgEngine = k }), "FgIndex")

    member _.MultiplierItems = [| "Auto"; "x2"; "x3"; "x4"; "x5"; "x6" |]
    member this.MultiplierIndex
        with get () = indexOf multKeys options.FgMultiplier
        and set (v: int) = this.SetChoice(multKeys, v, options.FgMultiplier, (fun k -> { options with FgMultiplier = k }), "MultiplierIndex")

    member _.SpoofItems = [| "Auto"; "On (as NVIDIA)"; "Off" |]
    member this.SpoofIndex
        with get () = indexOf spoofKeys options.Spoofing
        and set (v: int) = this.SetChoice(spoofKeys, v, options.Spoofing, (fun k -> { options with Spoofing = k }), "SpoofIndex")

    member _.FpsItems = [| "Off"; "30"; "60"; "90"; "120"; "144"; "165"; "240" |]
    member this.FpsIndex
        with get () = indexOf fpsKeys options.FpsLimit
        and set (v: int) = this.SetChoice(fpsKeys, v, options.FpsLimit, (fun k -> { options with FpsLimit = k }), "FpsIndex")

    member this.LoadReshade
        with get () = options.LoadReshade = "true"
        and set (v: bool) =
            persist { options with LoadReshade = (if v then "true" else "") } true
            this.RaisePropertyChanged("LoadReshade")

    member this.LoadAsi
        with get () = options.LoadAsi = "true"
        and set (v: bool) =
            persist { options with LoadAsi = (if v then "true" else "") } true
            this.RaisePropertyChanged("LoadAsi")

    /// A reinstall leaves the OptiScaler.ini already beside the game as it is
    /// (the settings above are still written into it).
    member this.KeepIni
        with get () = options.KeepIni = "true"
        and set (v: bool) =
            persist { options with KeepIni = (if v then "true" else "") } false
            this.RaisePropertyChanged("KeepIni")

    member private this.SetChoice(keys: string[], v: int, current: string, update: string -> GameOptions.Options, name: string) =
        if v >= 0 && v < keys.Length && keys.[v] <> current then
            persist (update keys.[v]) true
            this.RaisePropertyChanged(name)

    // ---------------- OptiScaler version ----------------
    member _.OptiVersionItems = optiChoices |> Array.map snd
    member this.OptiVersionIndex
        with get () =
            optiChoices |> Array.tryFindIndex (fun (k, _) -> k = options.OptiVersion) |> Option.defaultValue 0
        and set (v: int) =
            if v >= 0 && v < optiChoices.Length && fst optiChoices.[v] <> options.OptiVersion then
                persist { options with OptiVersion = fst optiChoices.[v] } true
                this.RaisePropertyChanged("OptiVersionIndex")

    /// "OptiScaler 1.0.0 is installed" on a game that has it.
    member _.InstalledVersionText =
        match OptiInstaller.readRecord game with
        | Some r when card.IsInstalled && not (String.IsNullOrWhiteSpace(r.OptiVersion)) ->
            sprintf "OptiScaler %s is installed on this game" r.OptiVersion
        | _ -> ""

    member this.HasInstalledVersion = this.InstalledVersionText <> ""

    // ---------------- Manual: tools ----------------
    member _.OpenFolderCommand = openFolderCommand
    member _.OpenIniCommand = openIniCommand
    member _.LaunchCommand = launchCommand
    member _.HasIni = hasIni ()

    member _.InstallCommand = installCommand
    member _.UninstallCommand = uninstallCommand
    member _.CloseCommand = closeCommand
