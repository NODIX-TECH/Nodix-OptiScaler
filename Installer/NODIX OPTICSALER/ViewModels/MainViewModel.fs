namespace NODIX_OPTICSALER.ViewModels

open System
open System.Collections.ObjectModel
open System.Threading.Tasks
open Avalonia.Threading
open CommunityToolkit.Mvvm.Input
open NODIX_OPTICSALER.Models
open NODIX_OPTICSALER.Services

type MainViewModel() as this =
    inherit ViewModelBase()

    let allGames = ResizeArray<GameCardViewModel>()
    let games = ObservableCollection<GameCardViewModel>()

    let mutable section = "auto"
    let mutable searchText = ""
    let mutable statusText = ""
    let mutable isScanning = false
    let mutable customize: CustomizeViewModel = Unchecked.defaultof<CustomizeViewModel>
    let mutable logEnabled = AppLog.isEnabled ()
    let mutable logStatus = ""
    let mutable isSendingLog = false

    /// What the app says goes to the status line, and to the log while Log is
    /// on - without the running percentages, which would only fill it.
    let report (text: string) =
        this.StatusText <- text

        if not (isNull text)
           && not (text.StartsWith("Analyzing "))
           && not (Text.RegularExpressions.Regex.IsMatch(text, @"\.\.\. \d+%$")) then
            AppLog.write text

    let closeSheet () = this.Customize <- Unchecked.defaultof<CustomizeViewModel>

    let openCustomize (card: GameCardViewModel) =
        this.Customize <- CustomizeViewModel(card, false, closeSheet)

    let openManual (card: GameCardViewModel) =
        this.Customize <- CustomizeViewModel(card, true, closeSheet)

    let ring = ManualRingViewModel(openManual)
    let updates = UpdatesViewModel()

    /// The executable each game will be installed on (a Customize pick wins).
    let exeOf (g: GameItem) = GameOptions.executableFor g

    /// Reads every game the analysis store has no current record for, so
    /// Install and Customize are instant. Nothing shows when all are known.
    let analyzePending (items: GameItem list) =
        let read =
            AnalysisStore.refreshMissing items exeOf (fun index total title ->
                Dispatcher.UIThread.Post(fun () -> report (sprintf "Analyzing %d/%d - %s" index total title)))

        read

    /// The games the search lets through; the grid shows them a few at a time.
    let mutable shown: GameCardViewModel list = []

    // DLSS 5 MANAGER's reveal: a page, or a search, does not put every card
    // on screen at once. The first cards come in pairs on a short beat, each
    // rising and fading in (its style), then the rest of the list follows in
    // large steps so a long library is not drawn in one heavy frame.
    // The cards stay in the grid between visits (no rebuild, no new controls):
    // only their entry is played again.
    let revealTimer = DispatcherTimer(Interval = TimeSpan.FromMilliseconds(38.0))
    let mutable pending: GameCardViewModel list = []
    let mutable entered = 0
    let mutable inGrid: GameCardViewModel list = []

    let revealStep () =
        let take = if entered < 12 then 2 else Int32.MaxValue
        let now = List.truncate take pending
        pending <- List.skip now.Length pending
        entered <- entered + now.Length

        for card in now do
            card.IsEntered <- true

        if pending.IsEmpty then revealTimer.Stop()

    let reveal () =
        revealTimer.Stop()

        // The grid is refilled only when the search changed what it holds.
        if not (Object.ReferenceEquals(inGrid, shown)) then
            games.Clear()

            for card in shown do
                card.IsEntered <- false
                games.Add(card)

            inGrid <- shown
        else
            for card in shown do
                card.IsEntered <- false

        pending <- shown
        entered <- 0

        if not pending.IsEmpty then
            revealStep ()
            if not pending.IsEmpty then revealTimer.Start()

    let applyFilter () =
        let q = searchText.Trim()

        shown <-
            [ for card in allGames do
                  if q = "" || card.Title.Contains(q, StringComparison.OrdinalIgnoreCase) then
                      yield card ]

        // Only the section on screen does the work; the other catches up when opened.
        if section = "auto" then reveal ()
        ring.SetCards(shown)
        this.RaisePropertyChanged("HasNoGames")

    /// The search waits for a pause in the typing, so each letter does not
    /// rebuild the grid and the ring.
    let searchTimer = DispatcherTimer(Interval = TimeSpan.FromMilliseconds(160.0))

    let fill (items: GameItem list) =
        allGames.Clear()

        for g in items do
            let card = GameCardViewModel(g, report, openCustomize)
            card.CheckOtherOptiScaler()
            allGames.Add(card)

        applyFilter ()

    let scan () =
        if not isScanning then
            this.IsScanning <- true

            Task.Run(fun () ->
                try
                    // Games added by hand are kept, as DLSS 5 MANAGER does.
                    let custom =
                        try GameScanner.loadCachedGames () |> List.filter (fun g -> g.LauncherTypeName = "CUSTOM")
                        with _ -> []

                    let scanned =
                        GameScanner.scanAllGamesAsync (fun progress ->
                            Dispatcher.UIThread.Post(fun () -> report progress))
                        |> Async.RunSynchronously

                    let found =
                        GameScanner.deduplicateGames (scanned @ custom) |> List.sortBy (fun g -> g.Title)

                    GameScanner.saveGamesToCache found
                    GameScanner.writeCacheVersion (GameScanner.appVersion ())

                    Dispatcher.UIThread.Post(fun () -> fill found)

                    // Every title read once and kept, as DLSS 5 MANAGER does.
                    analyzePending found |> ignore

                    Dispatcher.UIThread.Post(fun () ->
                        this.IsScanning <- false
                        report (sprintf "%d games" found.Length))
                with ex ->
                    Dispatcher.UIThread.Post(fun () ->
                        this.IsScanning <- false
                        report ("Scan failed: " + ex.Message)))
            |> ignore

    let showAuto = RelayCommand(fun () -> this.Section <- "auto")
    let showManual = RelayCommand(fun () -> this.Section <- "manual")
    let showHelp = RelayCommand(fun () -> this.Section <- "help")

    let showDownloads =
        RelayCommand(fun () ->
            this.Section <- "downloads"
            updates.MarkSeen())

    let rescan = RelayCommand(fun () -> scan ())

    /// HELP -> Send log: the zip goes to the NODIX Discord, the answer shows under the button.
    let sendLog =
        RelayCommand(fun () ->
            if not isSendingLog then
                this.IsSendingLog <- true
                this.LogStatus <- "Sending..."

                async {
                    let! result = LogSender.send ()

                    Dispatcher.UIThread.Post(fun () ->
                        this.IsSendingLog <- false

                        this.LogStatus <-
                            match result with
                            | Ok summary -> "Sent to NODIX support - " + summary + "."
                            | Error message -> message)
                }
                |> Async.Start)

    /// The Help page's links.
    let openLink =
        RelayCommand<string>(fun (url: string) ->
            if not (String.IsNullOrWhiteSpace(url)) then
                try Diagnostics.Process.Start(Diagnostics.ProcessStartInfo(url, UseShellExecute = true)) |> ignore
                with _ -> ())

    do
        revealTimer.Tick.Add(fun _ -> revealStep ())

        searchTimer.Tick.Add(fun _ ->
            searchTimer.Stop()
            applyFilter ())

    /// DLSS 5 MANAGER's start: the library from the cache straight away, and
    /// the disk is walked again by itself only when there is no cache yet or a
    /// new build wrote none. Otherwise only games never analyzed are read, and
    /// Rescan walks the library on demand.
    member this.Start() =
        let cached = GameScanner.loadCachedGames ()
        let newBuild = GameScanner.readCacheVersion () <> GameScanner.appVersion ()

        // Releases: the cached list at once, GitHub only if the last check is 10 min old.
        updates.Start()

        if not cached.IsEmpty then
            fill cached
            report (sprintf "%d games" cached.Length)

        if cached.IsEmpty || newBuild then
            scan ()
        else
            this.IsScanning <- true

            Task.Run(fun () ->
                let read = try analyzePending cached with _ -> 0

                Dispatcher.UIThread.Post(fun () ->
                    this.IsScanning <- false
                    if read > 0 then report (sprintf "%d games" cached.Length)))
            |> ignore

    member _.RescanCommand = rescan

    member this.Customize
        with get () = customize
        and set (value: CustomizeViewModel) =
            if this.SetProperty(&customize, value) then
                this.RaisePropertyChanged("IsCustomizeOpen")

    member _.IsCustomizeOpen = not (isNull (box customize))

    member _.Games = games
    member _.Ring = ring
    member _.Updates = updates

    /// Search and Game List are at the top of Auto and Manual alike.
    member _.ShowTopBar = section = "auto" || section = "manual"

    member _.HasNoGames = shown.IsEmpty && not isScanning

    member this.Section
        with get () = section
        and set (value: string) =
            if this.SetProperty(&section, value) then
                // Each page enters as it opens; the one left stops moving.
                if value = "auto" then reveal ()
                else
                    // The cards leave while the grid is hidden (their fade-out
                    // is not seen), so they are ready to enter on the next visit.
                    revealTimer.Stop()
                    pending <- []
                    for card in inGrid do card.IsEntered <- false

                if value = "manual" then ring.Activate() else ring.Deactivate()

                this.RaisePropertyChanged("IsAuto")
                this.RaisePropertyChanged("IsManual")
                this.RaisePropertyChanged("IsHelp")
                this.RaisePropertyChanged("IsDownloads")
                this.RaisePropertyChanged("ShowTopBar")

    member _.IsAuto = section = "auto"
    member _.IsManual = section = "manual"
    member _.IsHelp = section = "help"
    member _.IsDownloads = section = "downloads"

    member this.SearchText
        with get () = searchText
        and set (value: string) =
            if this.SetProperty(&searchText, (if isNull value then "" else value)) then
                searchTimer.Stop()
                searchTimer.Start()

    member this.StatusText
        with get () = statusText
        and set (value: string) = this.SetProperty(&statusText, value) |> ignore

    member this.IsScanning
        with get () = isScanning
        and set (value: bool) =
            if this.SetProperty(&isScanning, value) then
                this.RaisePropertyChanged("HasNoGames")

    member _.ShowAutoCommand = showAuto
    member _.ShowManualCommand = showManual
    member _.ShowHelpCommand = showHelp
    member _.ShowDownloadsCommand = showDownloads
    member _.OpenLinkCommand = openLink
    member _.SendLogCommand = sendLog

    /// HELP -> Log: off by default. Turned on or off, the games already
    /// installed follow (OptiScaler.ini LogToFile), off the UI thread.
    member this.LogEnabled
        with get () = logEnabled
        and set (value: bool) =
            if this.SetProperty(&logEnabled, value) then
                AppLog.setEnabled value
                Task.Run(fun () -> OptiInstaller.applyLogSetting value) |> ignore

                this.LogStatus <-
                    if value then "Log is on: the app and OptiScaler in your games keep a log."
                    else "Log is off: nothing is written to your disk."

    member this.LogStatus
        with get () = logStatus
        and set (value: string) = this.SetProperty(&logStatus, value) |> ignore

    member this.IsSendingLog
        with get () = isSendingLog
        and set (value: bool) = this.SetProperty(&isSendingLog, value) |> ignore

    /// Add Game: the user points at the executable (DLSS 5 MANAGER's
    /// AddSingleGameExecutable). The card joins the list and the cache.
    member this.AddGameExecutable(exePath: string) =
        if not (String.IsNullOrWhiteSpace(exePath)) && IO.File.Exists(exePath) then
            let fileName = IO.Path.GetFileName(exePath)
            report (sprintf "Reading %s..." fileName)

            Task.Run(fun () ->
                let built =
                    try
                        let folderPath = IO.Path.GetDirectoryName(exePath)
                        let rawName = IO.Path.GetFileNameWithoutExtension(exePath)
                        let folderName = IO.Path.GetFileName(folderPath)

                        let title =
                            if folderName.Length > 2 && not (folderName.ToLowerInvariant().Contains("bin")) then
                                folderName
                            else
                                rawName

                        let item = GameScanner.createCustomGameItem title folderPath exePath
                        (try AnalysisStore.getOrAnalyze item exePath |> ignore with _ -> ())
                        Some item
                    with _ ->
                        None

                Dispatcher.UIThread.Post(fun () ->
                    match built with
                    | Some item ->
                        let card = GameCardViewModel(item, report, openCustomize)
                        card.CheckOtherOptiScaler()
                        allGames.Add(card)
                        applyFilter ()

                        try GameScanner.saveGamesToCache [ for c in allGames -> c.Game ]
                        with _ -> ()

                        report (sprintf "%s added" card.Title)
                    | None -> report (sprintf "Could not read %s" fileName)))
            |> ignore

    /// Add game folder (DLSS 5 MANAGER's AddCustomFolder): a game's own folder,
    /// or a folder holding several games, each found by its real executable.
    member this.AddGameFolder(folderPath: string) =
        if not (String.IsNullOrWhiteSpace(folderPath)) && IO.Directory.Exists(folderPath) then
            this.IsScanning <- true
            report (sprintf "Searching %s..." (IO.Path.GetFileName(folderPath.TrimEnd('\\', '/'))))

            Task.Run(fun () ->
                let found = try GameScanner.scanCustomFolder folderPath with _ -> []

                Dispatcher.UIThread.Post(fun () ->
                    let added = ResizeArray<GameItem>()

                    for g in found do
                        let known =
                            allGames
                            |> Seq.exists (fun c ->
                                String.Equals(c.Game.InstallDirectory, g.InstallDirectory, StringComparison.OrdinalIgnoreCase)
                                || String.Equals(c.Game.TargetExecutablePath, g.TargetExecutablePath, StringComparison.OrdinalIgnoreCase))

                        if not known then
                            let card = GameCardViewModel(g, report, openCustomize)
                            card.CheckOtherOptiScaler()
                            allGames.Add(card)
                            added.Add(g)

                    applyFilter ()

                    try GameScanner.saveGamesToCache [ for c in allGames -> c.Game ]
                    with _ -> ()

                    report (
                        if added.Count = 0 then "No new game was found in that folder."
                        else sprintf "%d game(s) added" added.Count
                    )

                    // Read once, so Install is instant.
                    let toRead = List.ofSeq added

                    Task.Run(fun () ->
                        (try analyzePending toRead |> ignore with _ -> ())
                        Dispatcher.UIThread.Post(fun () -> this.IsScanning <- false))
                    |> ignore))
            |> ignore
