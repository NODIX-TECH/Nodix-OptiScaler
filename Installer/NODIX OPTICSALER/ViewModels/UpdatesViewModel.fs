namespace NODIX_OPTICSALER.ViewModels

open System
open System.Collections.ObjectModel
open System.Diagnostics
open System.IO
open System.Threading.Tasks
open Avalonia
open Avalonia.Controls.ApplicationLifetimes
open Avalonia.Threading
open CommunityToolkit.Mvvm.Input
open NODIX_OPTICSALER.Services

module private Text =
    let date (iso: string) =
        match DateTime.TryParse(iso, null, Globalization.DateTimeStyles.RoundtripKind) with
        | true, t -> t.ToLocalTime().ToString("d MMM yyyy")
        | _ -> ""

    let size (bytes: int64) =
        if bytes <= 0L then "" else sprintf "%.0f MB" (float bytes / 1048576.0)

/// One OptiScaler release on the Help page.
type OptiVersionItem(r: Releases.Release, isLatest: bool, owner: UpdatesViewModel) as this =
    inherit ViewModelBase()

    let mutable busy = false
    let mutable status = ""

    member _.Tag = r.Tag
    member _.Title = if String.IsNullOrWhiteSpace(r.Name) then "OptiScaler " + r.Tag else r.Name
    member _.Details = String.Join("  ·  ", [ Text.date r.PublishedAt; Text.size r.RarSize ] |> List.filter (fun x -> x <> ""))
    member _.IsLatest = isLatest
    member _.IsDownloaded = Releases.isDownloaded r.Tag
    member _.CanDownload = not busy && not (Releases.isDownloaded r.Tag)
    member _.CanDelete = not busy && Releases.isDownloaded r.Tag

    member this.Status
        with get () = status
        and set (v: string) = this.SetProperty(&status, v) |> ignore

    member this.Busy
        with get () = busy
        and set (v: bool) =
            if this.SetProperty(&busy, v) then this.Refresh()

    member this.Refresh() =
        for p in [ "IsDownloaded"; "CanDownload"; "CanDelete"; "StateText" ] do
            this.RaisePropertyChanged(p)

    /// One line under the title: what is true right now.
    member _.StateText =
        if busy then "" elif Releases.isDownloaded r.Tag then "On this PC - installs use it directly" else "Downloads when you install it"

    /// Ahead of an install: download it now, so the install is instant.
    member val DownloadCommand =
        RelayCommand(fun () ->
            if not this.Busy then
                this.Busy <- true

                Task.Run(fun () ->
                    let result =
                        Releases.ensurePayload r.Tag (fun s -> Dispatcher.UIThread.Post(fun () -> this.Status <- s))

                    Dispatcher.UIThread.Post(fun () ->
                        this.Busy <- false

                        this.Status <-
                            match result with
                            | Ok _ -> "Ready"
                            | Error e -> e))
                |> ignore)

    member val DeleteCommand =
        RelayCommand(fun () ->
            Releases.deletePayload r.Tag
            this.Status <- ""
            this.Refresh())

/// One app release on the Help page.
and AppVersionItem(r: Releases.Release, owner: UpdatesViewModel) as this =
    inherit ViewModelBase()

    let current = Releases.appVersion ()
    let v = Releases.parseVersion r.Tag
    let mutable status = ""
    let mutable busy = false

    member _.Tag = r.Tag
    member _.Title = "NODIX OptiScaler " + r.Tag
    member _.Details = String.Join("  ·  ", [ Text.date r.PublishedAt; Text.size r.ExeSize ] |> List.filter (fun x -> x <> ""))
    member _.IsCurrent = v = current
    member _.IsNewer = v > current
    member _.CanSwitch = not busy && v <> current
    member _.ActionText = if v > current then "Update" else "Go back to this"

    member this.Status
        with get () = status
        and set (v: string) = this.SetProperty(&status, v) |> ignore

    /// Downloads that build beside this one, starts it, and this one closes
    /// (the new one removes this file once it has gone).
    member val SwitchCommand =
        RelayCommand(fun () ->
            if not busy then
                busy <- true
                this.RaisePropertyChanged("CanSwitch")

                Task.Run(fun () ->
                    let result = Releases.switchApp r (fun s -> Dispatcher.UIThread.Post(fun () -> this.Status <- s))

                    Dispatcher.UIThread.Post(fun () ->
                        match result with
                        | Ok() ->
                            match Application.Current.ApplicationLifetime with
                            | :? IClassicDesktopStyleApplicationLifetime as desktop -> desktop.Shutdown()
                            | _ -> ()
                        | Error e ->
                            busy <- false
                            this.Status <- e
                            this.RaisePropertyChanged("CanSwitch")))
                |> ignore)

/// The Help page's releases, and the dot on HELP when there is something new.
and UpdatesViewModel() as this =
    inherit ViewModelBase()

    let optiVersions = ObservableCollection<OptiVersionItem>()
    let appVersions = ObservableCollection<AppVersionItem>()
    let mutable cache = Releases.load ()
    let mutable checking = false
    let mutable hasNews = false

    let seenPath () = Path.Combine(Releases.dataRoot (), "seen_release.txt")

    let newestTag () =
        cache.Releases |> Array.tryHead |> Option.map (fun r -> r.Tag) |> Option.defaultValue ""

    let fill () =
        optiVersions.Clear()
        appVersions.Clear()
        let opti = Releases.optiReleases cache

        opti |> Array.iteri (fun i r -> optiVersions.Add(OptiVersionItem(r, (i = 0), this)))

        for r in Releases.appReleases cache do
            appVersions.Add(AppVersionItem(r, this))

        // New since the Help page was last opened, or a newer app than this one.
        let seen = try File.ReadAllText(seenPath ()).Trim() with _ -> ""
        let appNewer = Releases.appReleases cache |> Array.exists (fun r -> Releases.parseVersion r.Tag > Releases.appVersion ())
        hasNews <- appNewer || (newestTag () <> "" && newestTag () <> seen)

        for p in [ "HasNews"; "HasOptiVersions"; "HasAppVersions"; "CheckedText"; "UpdateText"; "HasUpdate"; "LatestOptiText" ] do
            this.RaisePropertyChanged(p)

    /// Only at the app's start, and only when the saved time of the last check
    /// is ten minutes old or more: no timer, nothing runs while the app is open.
    let check () =
        if not checking then
            checking <- true
            this.RaisePropertyChanged("IsChecking")

            Task.Run(fun () ->
                let (c, _) = Releases.refreshIfStale ()

                Dispatcher.UIThread.Post(fun () ->
                    cache <- c
                    checking <- false
                    this.RaisePropertyChanged("IsChecking")
                    fill ()))
            |> ignore

    let openPageCommand =
        RelayCommand(fun () ->
            try Process.Start(ProcessStartInfo(Releases.releasesPage, UseShellExecute = true)) |> ignore with _ -> ())

    do
        fill ()

        // A version downloaded by an install, or removed, shows at once.
        Releases.payloadsChanged.Publish.Add(fun () ->
            Dispatcher.UIThread.Post(fun () ->
                for item in optiVersions do
                    item.Refresh()))

    /// On start: what the last check found at once, then GitHub only if the
    /// last check was ten minutes ago or more.
    member _.Start() = check ()

    member _.OptiVersions = optiVersions
    member _.AppVersions = appVersions
    member _.HasOptiVersions = optiVersions.Count > 0
    member _.HasAppVersions = appVersions.Count > 0
    member _.IsChecking = checking
    member _.HasNews = hasNews
    member _.CurrentVersionText = "This app: " + Releases.appVersionText ()
    member _.OpenPageCommand = openPageCommand

    member _.LatestOptiText =
        match Releases.optiReleases cache |> Array.tryHead with
        | Some r -> "Latest OptiScaler: " + r.Tag
        | None -> "No OptiScaler release found yet"

    member _.HasUpdate =
        Releases.appReleases cache |> Array.exists (fun r -> Releases.parseVersion r.Tag > Releases.appVersion ())

    member _.UpdateText =
        match Releases.appReleases cache |> Array.tryFind (fun r -> Releases.parseVersion r.Tag > Releases.appVersion ()) with
        | Some r -> sprintf "NODIX OptiScaler %s is out" r.Tag
        | None -> ""

    member _.CheckedText =
        match Releases.fetchedAt cache with
        | None -> "Not checked yet - checked when the app starts"
        | Some t -> "Last checked " + t.ToLocalTime().ToString("d MMM yyyy, HH:mm") + " - checked again when the app starts"

    /// Opening Downloads: what is listed there has now been seen.
    member this.MarkSeen() =
        try File.WriteAllText(seenPath (), newestTag ()) with _ -> ()

        let appNewer = this.HasUpdate
        hasNews <- appNewer
        this.RaisePropertyChanged("HasNews")
