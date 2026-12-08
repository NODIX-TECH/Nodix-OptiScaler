namespace NODIX_OPTICSALER.Services

open System
open System.Collections.Generic
open System.IO
open System.Text.Json
open NODIX_OPTICSALER.Models

/// Persistent per-game deep-scan cache (DLSS 5 MANAGER's AnalysisStore, cut to
/// what an OptiScaler install needs).
///
/// The real executable, its architecture and graphics API, an anti-cheat and a
/// ReShade already in the folder are read once - during the library scan, or
/// when a game is added by hand - and kept on disk. Pressing Install afterwards
/// never walks the game folder or reads the executable again.
module AnalysisStore =

    [<CLIMutable>]
    type GameAnalysis =
        { GameId: string
          ExecutablePath: string
          /// Size and write time of that executable when it was read: a game
          /// update that replaces it makes the record stale.
          ExecutableStamp: string
          /// "64" / "32" / "".
          Arch: string
          /// dx12 / dx11 / dx9 / vulkan / opengl / "".
          Api: string
          /// The anti-cheat's name, "" when none was found.
          AntiCheat: string
          ReShadeInstalled: bool
          AnalyzedAtUtc: string }

    let private storeLock = obj ()
    let private store = Dictionary<string, GameAnalysis>(StringComparer.OrdinalIgnoreCase)
    let mutable private isLoaded = false

    let private storePath () =
        let dir =
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "NODIX OptiScaler")

        Directory.CreateDirectory(dir) |> ignore
        Path.Combine(dir, "analysis_cache_v1.json")

    let key (game: GameItem) =
        if String.IsNullOrWhiteSpace(game.AppId) then game.Title else game.AppId

    let stampOf (exePath: string) =
        try
            let info = FileInfo(exePath)
            if info.Exists then sprintf "%d:%d" info.Length info.LastWriteTimeUtc.Ticks else ""
        with _ ->
            ""

    // =====================================================================
    // PERSISTENCE
    // =====================================================================
    let private loadUnsafe () =
        if not isLoaded then
            isLoaded <- true

            try
                let path = storePath ()

                if File.Exists(path) then
                    let options = JsonSerializerOptions()
                    options.PropertyNameCaseInsensitive <- true
                    let items = JsonSerializer.Deserialize<GameAnalysis[]>(File.ReadAllText(path), options)

                    if not (isNull (box items)) then
                        for item in items do
                            if not (String.IsNullOrWhiteSpace(item.GameId)) then
                                store.[item.GameId] <- item
            with _ ->
                ()

    let private saveUnsafe () =
        try
            let options = JsonSerializerOptions()
            options.WriteIndented <- true
            File.WriteAllText(storePath (), JsonSerializer.Serialize(store.Values |> Seq.toArray, options))
        with _ ->
            ()

    let save () =
        lock storeLock (fun () ->
            loadUnsafe ()
            saveUnsafe ())

    /// The stored record, only while it still describes the executable on disk.
    let tryGet (game: GameItem) (exePath: string) : GameAnalysis option =
        lock storeLock (fun () ->
            loadUnsafe ()

            match store.TryGetValue(key game) with
            | true, v when
                String.Equals(v.ExecutablePath, exePath, StringComparison.OrdinalIgnoreCase)
                && v.ExecutableStamp = stampOf exePath
                ->
                Some v
            | _ -> None)

    let private put (analysis: GameAnalysis) =
        lock storeLock (fun () ->
            loadUnsafe ()
            store.[analysis.GameId] <- analysis)

    let clear () =
        lock storeLock (fun () ->
            isLoaded <- true
            store.Clear()
            saveUnsafe ())

    // =====================================================================
    // ANALYSIS
    // =====================================================================
    /// Full read of one game's executable. The expensive part (the API is read
    /// from the executable's own bytes), so it runs once per executable.
    let analyze (game: GameItem) (exePath: string) : GameAnalysis =
        let has = not (String.IsNullOrWhiteSpace(exePath)) && File.Exists(exePath)

        { GameId = key game
          ExecutablePath = exePath
          ExecutableStamp = stampOf exePath
          Arch = (if has then GameAnalyzer.detectArchitecture exePath else "")
          Api = (if has then GameAnalyzer.detectGraphicsApi exePath else "")
          AntiCheat =
            (try AntiCheat.detect game.Title game.InstallDirectory exePath |> Option.defaultValue ""
             with _ -> "")
          ReShadeInstalled = has && GameAnalyzer.isReShadeInstalled exePath
          AnalyzedAtUtc = DateTime.UtcNow.ToString("o") }

    /// The record for this executable: from the store, or read now and kept.
    let getOrAnalyze (game: GameItem) (exePath: string) : GameAnalysis =
        match tryGet game exePath with
        | Some a -> a
        | None ->
            let a = analyze game exePath
            put a
            save ()
            a

    /// Reads every game the store has no current record for, and saves once.
    /// `exeOf` gives the executable each game will be installed on.
    let refreshMissing (games: GameItem list) (exeOf: GameItem -> string) (onProgress: int -> int -> string -> unit) =
        let pending = games |> List.filter (fun g -> (tryGet g (exeOf g)).IsNone)
        let total = pending.Length
        let mutable index = 0

        for game in pending do
            index <- index + 1
            onProgress index total game.Title

            try
                put (analyze game (exeOf game))
            with _ ->
                ()

        if total > 0 then save ()
        total
