namespace NODIX_OPTICSALER.ViewModels

open System
open System.IO
open System.Text.RegularExpressions
open System.Threading.Tasks
open Avalonia.Media
open Avalonia.Media.Imaging
open Avalonia.Threading
open CommunityToolkit.Mvvm.Input
open NODIX_OPTICSALER.Models
open NODIX_OPTICSALER.Services

/// One game card. Ported from DLSS 5 MANAGER's GameCardViewModel: the cover
/// comes from the scan, or from Steam's library images when the scan found none.
type GameCardViewModel(game: GameItem, report: string -> unit, openCustomize: GameCardViewModel -> unit) as this =
    inherit ViewModelBase()

    let mutable currentGame = game
    let mutable bannerBitmap: Bitmap option = None
    let mutable isBitmapLoaded = false
    let mutable coverRequested = false
    let mutable isInstalled = OptiInstaller.isInstalled game
    let mutable isBusy = false
    let coverChanged = Event<unit>()
    let mutable isEntered = true
    /// What OptiScaler is beside the game (ours, another, none): read off the
    /// UI thread, by the files' details.
    let mutable presence = OptiInstaller.NoOptiScaler

    let checkOther () =
        let g = currentGame

        Task.Run(fun () ->
            let found = OptiInstaller.detect g
            Dispatcher.UIThread.Post(fun () -> this.SetPresence(found)))
        |> ignore

    let cleanDisplayTitle (raw: string) =
        let cleaned = Regex.Replace(raw, @"\[.*?\]|\(.*?\)", "").Trim()
        if String.IsNullOrWhiteSpace(cleaned) then raw else cleaned

    let fetchCover () =
        if not coverRequested then
            coverRequested <- true
            let appId = currentGame.AppId
            let title = currentGame.Title

            Task.Run(fun () ->
                let file = SteamCovers.resolve appId title

                if file <> "" then
                    Dispatcher.UIThread.Post(fun () -> this.SetBanner(file)))
            |> ignore

    let decode (width: int) =
        try
            let path = currentGame.LocalBannerPath

            if not (String.IsNullOrWhiteSpace(path)) && File.Exists(path) then
                use stream = File.OpenRead(path)
                Some(Bitmap.DecodeToWidth(stream, width, BitmapInterpolationMode.HighQuality))
            else
                fetchCover ()
                None
        with _ ->
            None

    /// The Auto grid's cover: its cards are 196 px wide, so 380 px stays sharp
    /// up to 190% display scaling at a third of the memory of the full cover.
    let loadBitmap () =
        if not isBitmapLoaded then
            isBitmapLoaded <- true
            bannerBitmap <- decode 380

    /// The Manual ring's cover, up to the cover's own 600 px: its front card is
    /// drawn large on a big window. Read only for cards standing on the ring.
    let mutable largeBitmap: Bitmap option = None
    let mutable isLargeLoaded = false

    let loadLarge () =
        if not isLargeLoaded then
            isLargeLoaded <- true
            largeBitmap <- decode 600

    let mutable busyText = ""
    /// An anti-cheat was found: the first press only warns, the second installs.
    let mutable antiCheatWarned = false

    let runInstall () =
        this.BusyText <- "Installing..."
        this.IsBusy <- true
        let g = currentGame
        report (sprintf "Installing OptiScaler on %s..." (cleanDisplayTitle g.Title))

        Task.Run(fun () ->
            let outcome =
                OptiInstaller.install g (fun step ->
                    Dispatcher.UIThread.Post(fun () ->
                        report step
                        // The first install of a version downloads it: the card shows how far.
                        let m = Regex.Match(step, @"(\d+)%")

                        if step.StartsWith("Downloading") && m.Success then
                            this.BusyText <- sprintf "Downloading %s%%" m.Groups.[1].Value
                        elif step.StartsWith("Unpacking") then
                            this.BusyText <- "Unpacking..."
                        elif step.StartsWith("Copying") then
                            this.BusyText <- "Installing..."))

            Dispatcher.UIThread.Post(fun () ->
                this.IsBusy <- false
                this.RefreshInstalled()
                report ((cleanDisplayTitle g.Title) + ": " + outcome.Message)))
        |> ignore

    let install () =
        if not isBusy then
            if antiCheatWarned then
                runInstall ()
            else
                // The anti-cheat check reads the stored analysis (instant after a
                // scan), off the UI thread in case this game was never read.
                this.BusyText <- "Checking..."
                this.IsBusy <- true
                let g = currentGame

                Task.Run(fun () ->
                    let (_, _, _, antiCheat) = try OptiInstaller.plan g with _ -> ("", "", "", "")

                    Dispatcher.UIThread.Post(fun () ->
                        this.IsBusy <- false

                        if antiCheat <> "" then
                            antiCheatWarned <- true
                            this.RaisePropertyChanged("InstallLabel")

                            report (
                                sprintf
                                    "%s uses %s. OptiScaler's DLLs can get you banned online - press Install anyway to continue."
                                    (cleanDisplayTitle g.Title)
                                    antiCheat
                            )
                        else
                            runInstall ()))
                |> ignore

    let uninstall () =
        if not isBusy then
            this.BusyText <- "Removing..."
            this.IsBusy <- true
            let g = currentGame
            report (sprintf "Removing OptiScaler from %s..." (cleanDisplayTitle g.Title))

            Task.Run(fun () ->
                let outcome =
                    OptiInstaller.uninstall g (fun step -> Dispatcher.UIThread.Post(fun () -> report step))

                Dispatcher.UIThread.Post(fun () ->
                    this.IsBusy <- false
                    this.RefreshInstalled()
                    report ((cleanDisplayTitle g.Title) + ": " + outcome.Message)))
            |> ignore

    let installCommand = RelayCommand(fun () -> install ())
    let uninstallCommand = RelayCommand(fun () -> uninstall ())
    let customizeCommand = RelayCommand(fun () -> openCustomize this)

    member _.Game = currentGame

    member this.SetBanner(path: string) =
        currentGame <- { currentGame with LocalBannerPath = path }
        bannerBitmap <- None
        isBitmapLoaded <- false
        largeBitmap <- None
        isLargeLoaded <- false
        this.RaisePropertyChanged("BannerImage")
        this.RaisePropertyChanged("HasBannerImage")
        coverChanged.Trigger()

    member this.RefreshInstalled() =
        isInstalled <- OptiInstaller.isInstalled currentGame
        antiCheatWarned <- false
        // Ours went on (the other is replaced) or came off (the other is back).
        checkOther ()
        this.RaisePropertyChanged("IsInstalled")
        this.RaisePropertyChanged("IsNotInstalled")
        this.RaisePropertyChanged("HasOtherOptiScaler")
        this.RaisePropertyChanged("HasOurOptiScaler")
        this.RaisePropertyChanged("InstallLabel")
        this.RaisePropertyChanged("ShowInstall")
        this.RaisePropertyChanged("ShowUninstall")

    /// Install / Uninstall from the Customize sheet: the card shows the work.
    member _.Install() = install ()
    member _.InstallNow() = runInstall ()
    member _.Uninstall() = uninstall ()

    member _.Title = cleanDisplayTitle currentGame.Title
    member _.RawTitle = currentGame.Title
    member _.ExecutablePath = currentGame.TargetExecutablePath

    member _.BannerImage: Bitmap =
        loadBitmap ()

        match bannerBitmap with
        | Some bmp -> bmp
        | None -> null

    member _.HasBannerImage: bool =
        loadBitmap ()
        bannerBitmap.IsSome

    /// The ring's large cover (null while there is none).
    member _.LargeImage: Bitmap =
        loadLarge ()

        match largeBitmap with
        | Some bmp -> bmp
        | None -> null

    /// Raised when a cover arrives (from Steam) after the card was drawn.
    member _.CoverChanged = coverChanged

    member _.IsInstalled = isInstalled

    member this.SetPresence(p: OptiInstaller.OptiPresence) =
        if presence <> p then
            presence <- p
            this.RaisePropertyChanged("HasOtherOptiScaler")
            this.RaisePropertyChanged("HasOurOptiScaler")

    /// The red mark: an OptiScaler that is not ours is on this game; Install
    /// replaces it with ours.
    member _.HasOtherOptiScaler = not isInstalled && presence = OptiInstaller.Other

    /// The blue mark: ours is on this game - installed by this app (Uninstall
    /// offered), or a NODIX OptiScaler put in by hand (known by its details).
    member _.HasOurOptiScaler = isInstalled || presence = OptiInstaller.Ours

    /// The first look at the game folder, started by the list once the card exists.
    member _.CheckOtherOptiScaler() = checkOther ()

    /// Set by the grid, a few cards at a time, to play the card's entry.
    member this.IsEntered
        with get () = isEntered
        and set (v: bool) = this.SetProperty(&isEntered, v) |> ignore
    member _.IsNotInstalled = not isInstalled

    member _.InstallLabel = if antiCheatWarned then "Install anyway" else "Install"

    member this.BusyText
        with get () = busyText
        and set (value: string) = this.SetProperty(&busyText, value) |> ignore

    member this.IsBusy
        with get () = isBusy
        and set (value: bool) =
            if this.SetProperty(&isBusy, value) then
                this.RaisePropertyChanged("IsIdle")
                this.RaisePropertyChanged("ShowInstall")
                this.RaisePropertyChanged("ShowUninstall")

    member _.IsIdle = not isBusy

    /// The card's buttons: Install on a game without OptiScaler, Uninstall
    /// only on one this app installed it on.
    member _.ShowInstall = not isBusy && not isInstalled
    member _.ShowUninstall = not isBusy && isInstalled

    member _.InstallCommand = installCommand
    member _.UninstallCommand = uninstallCommand
    member _.CustomizeCommand = customizeCommand
