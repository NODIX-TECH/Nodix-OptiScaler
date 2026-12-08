namespace NODIX_OPTICSALER.Services

open System
open System.Diagnostics
open System.IO
open System.Net
open System.Net.Http
open System.Text.Json
open System.Threading

/// The NODIX OptiScaler releases on GitHub.
///
/// Each release may carry a .rar (that version of OptiScaler) and an .exe (that
/// version of this app). The list is fetched at most once every ten minutes per
/// machine and kept on disk, so a start shows what the last check found at once
/// and GitHub is not asked again on every launch. A re-check sends the last
/// ETag: an unchanged list comes back as 304, which GitHub does not count.
module Releases =

    let owner = "NODIX-TECH"
    let repo = "Nodix-OptiScaler"
    let releasesPage = sprintf "https://github.com/%s/%s/releases" owner repo
    let private apiUrl = sprintf "https://api.github.com/repos/%s/%s/releases?per_page=50" owner repo

    /// How long a fetched list is trusted before GitHub is asked again.
    let checkInterval = TimeSpan.FromMinutes(10.0)

    [<CLIMutable>]
    type Release =
        { Tag: string
          Name: string
          PublishedAt: string
          Notes: string
          RarName: string
          RarUrl: string
          RarSize: int64
          ExeName: string
          ExeUrl: string
          ExeSize: int64 }

    [<CLIMutable>]
    type Cache =
        { FetchedAtUtc: string
          ETag: string
          Releases: Release[] }

    let private emptyCache = { FetchedAtUtc = ""; ETag = ""; Releases = [||] }

    // =====================================================================
    // PATHS
    // =====================================================================
    let dataRoot () =
        let dir =
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "NODIX OptiScaler")

        Directory.CreateDirectory(dir) |> ignore
        dir

    let private cachePath () = Path.Combine(dataRoot (), "releases_cache.json")

    /// Downloaded OptiScaler versions live with the app's cache (beside the
    /// posters), one folder per release tag.
    let payloadsRoot () =
        let dir = Path.Combine(dataRoot (), "Cache", "OptiScaler")

        // Versions an earlier build kept in "Payloads" move over once.
        let old = Path.Combine(dataRoot (), "Payloads")

        if Directory.Exists(old) && not (Directory.Exists(dir)) then
            try
                Directory.CreateDirectory(Path.GetDirectoryName(dir)) |> ignore
                Directory.Move(old, dir)
            with _ ->
                ()

        // An empty one left behind goes.
        try
            if Directory.Exists(old) && Directory.GetFileSystemEntries(old).Length = 0 then Directory.Delete(old)
        with _ ->
            ()

        Directory.CreateDirectory(dir) |> ignore
        dir

    /// Raised (on any thread) when a version is downloaded or removed, so
    /// every list showing versions can update at once.
    let payloadsChanged = Event<unit>()

    let private safeTag (tag: string) =
        String(tag.ToCharArray() |> Array.map (fun c -> if Path.GetInvalidFileNameChars() |> Array.contains c then '_' else c))

    // =====================================================================
    // VERSIONS
    // =====================================================================
    /// "1.2.0", "v1.2", "1.2.0-beta" -> comparable; anything else sorts first.
    let parseVersion (tag: string) : Version =
        let t = if isNull tag then "" else tag.Trim().TrimStart('v', 'V')
        let core = t.Split('-', '+', ' ').[0]

        match Version.TryParse(core) with
        | true, v -> v
        | _ ->
            match Int32.TryParse(core) with
            | true, n -> Version(n, 0)
            | _ -> Version(0, 0)

    let appVersion () =
        let v = Reflection.Assembly.GetExecutingAssembly().GetName().Version
        if isNull v then Version(0, 0) else Version(v.Major, v.Minor, max 0 v.Build)

    let appVersionText () =
        let v = appVersion ()
        sprintf "%d.%d.%d" v.Major v.Minor (max 0 v.Build)

    // =====================================================================
    // CACHE
    // =====================================================================
    let private cacheLock = obj ()

    let load () : Cache =
        lock cacheLock (fun () ->
            try
                let p = cachePath ()

                if File.Exists(p) then
                    let options = JsonSerializerOptions()
                    options.PropertyNameCaseInsensitive <- true
                    let c = JsonSerializer.Deserialize<Cache>(File.ReadAllText(p), options)

                    if isNull (box c) then emptyCache
                    else { c with Releases = (if isNull c.Releases then [||] else c.Releases) }
                else
                    emptyCache
            with _ ->
                emptyCache)

    let private save (c: Cache) =
        lock cacheLock (fun () ->
            try
                let options = JsonSerializerOptions()
                options.WriteIndented <- true
                File.WriteAllText(cachePath (), JsonSerializer.Serialize(c, options))
            with _ ->
                ())

    let fetchedAt (c: Cache) =
        match DateTime.TryParse(c.FetchedAtUtc, null, Globalization.DateTimeStyles.RoundtripKind) with
        | true, t -> Some t
        | _ -> None

    /// When the list may be asked for again.
    let nextCheckAt (c: Cache) =
        match fetchedAt c with
        | Some t -> t + checkInterval
        | None -> DateTime.MinValue

    let isStale (c: Cache) = DateTime.UtcNow >= nextCheckAt c

    // =====================================================================
    // FETCH
    // =====================================================================
    let private client =
        lazy
            (let c = new HttpClient(Timeout = TimeSpan.FromMinutes(30.0))
             // GitHub requires a user agent; a plain product name, nothing about the user.
             c.DefaultRequestHeaders.UserAgent.ParseAdd("NODIX-OptiScaler")
             c)

    let private str (e: JsonElement) (name: string) =
        match e.TryGetProperty(name) with
        | true, v when v.ValueKind = JsonValueKind.String -> v.GetString()
        | _ -> ""

    let private parse (json: string) : Release[] =
        use doc = JsonDocument.Parse(json)

        [| for r in doc.RootElement.EnumerateArray() do
               let isDraft =
                   match r.TryGetProperty("draft") with
                   | true, v -> v.ValueKind = JsonValueKind.True
                   | _ -> false

               if not isDraft then
                   let assets =
                       match r.TryGetProperty("assets") with
                       | true, a when a.ValueKind = JsonValueKind.Array -> [ for x in a.EnumerateArray() -> x ]
                       | _ -> []

                   let pick (ext: string) =
                       assets
                       |> List.tryFind (fun a -> (str a "name").EndsWith(ext, StringComparison.OrdinalIgnoreCase))

                   let size (a: JsonElement option) =
                       match a with
                       | Some x ->
                           match x.TryGetProperty("size") with
                           | true, v when v.ValueKind = JsonValueKind.Number -> v.GetInt64()
                           | _ -> 0L
                       | None -> 0L

                   let rar = pick ".rar"
                   let exe = pick ".exe"

                   yield
                       { Tag = str r "tag_name"
                         Name = str r "name"
                         PublishedAt = str r "published_at"
                         Notes = str r "body"
                         RarName = (match rar with Some a -> str a "name" | None -> "")
                         RarUrl = (match rar with Some a -> str a "browser_download_url" | None -> "")
                         RarSize = size rar
                         ExeName = (match exe with Some a -> str a "name" | None -> "")
                         ExeUrl = (match exe with Some a -> str a "browser_download_url" | None -> "")
                         ExeSize = size exe } |]
        |> Array.sortByDescending (fun r -> parseVersion r.Tag)

    /// Asks GitHub only when the last answer is ten minutes old or more
    /// (`force` does not bypass that: the limit is the point). Returns the cache
    /// as it now stands, and whether GitHub was asked.
    let refreshIfStale () : Cache * bool =
        let current = load ()

        if not (isStale current) then
            (current, false)
        else
            try
                use request = new HttpRequestMessage(HttpMethod.Get, apiUrl)
                request.Headers.Accept.ParseAdd("application/vnd.github+json")

                if not (String.IsNullOrWhiteSpace(current.ETag)) then
                    request.Headers.TryAddWithoutValidation("If-None-Match", current.ETag) |> ignore

                use response = client.Value.Send(request)
                let now = DateTime.UtcNow.ToString("o")

                if response.StatusCode = HttpStatusCode.NotModified then
                    let c = { current with FetchedAtUtc = now }
                    save c
                    (c, true)
                elif response.IsSuccessStatusCode then
                    let json = response.Content.ReadAsStringAsync().GetAwaiter().GetResult()
                    let etag = if isNull response.Headers.ETag then "" else response.Headers.ETag.ToString()
                    let c = { FetchedAtUtc = now; ETag = etag; Releases = parse json }
                    save c
                    (c, true)
                else
                    // Rate-limited or down: wait out the interval before trying again.
                    let c = { current with FetchedAtUtc = now }
                    save c
                    (current, true)
            with _ ->
                (current, false)

    // =====================================================================
    // OPTISCALER VERSIONS (.rar)
    // =====================================================================
    let optiReleases (c: Cache) = c.Releases |> Array.filter (fun r -> r.RarUrl <> "")
    let appReleases (c: Cache) = c.Releases |> Array.filter (fun r -> r.ExeUrl <> "")

    let payloadDir (tag: string) = Path.Combine(payloadsRoot (), safeTag tag)

    let isDownloaded (tag: string) =
        let d = payloadDir tag
        Directory.Exists(d) && File.Exists(Path.Combine(d, "OptiScaler.dll"))

    /// Versions on this machine, newest first (usable with no network).
    let downloadedTags () =
        try
            Directory.GetDirectories(payloadsRoot ())
            |> Array.filter (fun d -> File.Exists(Path.Combine(d, "OptiScaler.dll")))
            |> Array.map Path.GetFileName
            |> Array.sortByDescending parseVersion
        with _ ->
            [||]

    /// The version an install uses: the one asked for, else the newest release,
    /// else the newest already on this machine.
    let resolveOptiTag (wanted: string) : string option =
        let c = load ()
        let known = optiReleases c |> Array.map (fun r -> r.Tag)

        if not (String.IsNullOrWhiteSpace(wanted)) && (Array.contains wanted known || isDownloaded wanted) then
            Some wanted
        elif known.Length > 0 then
            Some known.[0]
        else
            downloadedTags () |> Array.tryHead

    /// The version list for the Customize sheet: (key, label), "" = the newest.
    let optiChoices () : (string * string)[] =
        let releases = optiReleases (load ()) |> Array.map (fun r -> r.Tag)
        let local = downloadedTags () |> Array.filter (fun t -> not (Array.contains t releases))
        let all = Array.append releases local
        let state (t: string) = if isDownloaded t then "on this PC" else "downloads on install"

        Array.append
            [| ("",
                (match Array.tryHead all with
                 | Some t -> sprintf "Latest - %s  (%s)" t (state t)
                 | None -> "Latest")) |]
            (all |> Array.map (fun t -> (t, sprintf "%s  (%s)" t (state t))))

    let private downloadTo (url: string) (target: string) (expected: int64) (progress: float -> unit) =
        let part = target + ".part"

        use response =
            client.Value.GetAsync(url, HttpCompletionOption.ResponseHeadersRead).GetAwaiter().GetResult()

        response.EnsureSuccessStatusCode() |> ignore

        let total =
            if response.Content.Headers.ContentLength.HasValue then response.Content.Headers.ContentLength.Value
            else expected

        (
            use input = response.Content.ReadAsStream()
            use output = File.Create(part)
            let buffer = Array.zeroCreate<byte> (1024 * 256)
            let mutable read = input.Read(buffer, 0, buffer.Length)
            let mutable done' = 0L
            let mutable lastReport = DateTime.MinValue

            while read > 0 do
                output.Write(buffer, 0, read)
                done' <- done' + int64 read

                if total > 0L && (DateTime.UtcNow - lastReport).TotalMilliseconds > 150.0 then
                    lastReport <- DateTime.UtcNow
                    progress (float done' / float total)

                read <- input.Read(buffer, 0, buffer.Length)
        )

        if File.Exists(target) then File.Delete(target)
        File.Move(part, target)

    /// The folder that holds OptiScaler.dll in what the archive unpacked to
    /// (the files at the top, or inside one folder).
    let private findPayloadRoot (dir: string) =
        if File.Exists(Path.Combine(dir, "OptiScaler.dll")) then
            Some dir
        else
            Directory.GetFiles(dir, "OptiScaler.dll", SearchOption.AllDirectories)
            |> Array.sortBy (fun f -> f.Length)
            |> Array.tryHead
            |> Option.map Path.GetDirectoryName

    let private downloadLock = new SemaphoreSlim(1, 1)

    /// That version of OptiScaler on this machine: downloaded from the release
    /// and unpacked the first time, from the folder every time after.
    let ensurePayload (tag: string) (report: string -> unit) : Result<string, string> =
        downloadLock.Wait()

        try
            try
                if isDownloaded tag then
                    Ok(payloadDir tag)
                else
                    match optiReleases (load ()) |> Array.tryFind (fun r -> r.Tag = tag) with
                    | None -> Error(sprintf "OptiScaler %s was not found in the releases." tag)
                    | Some r ->
                        let root = payloadsRoot ()
                        let archive = Path.Combine(root, safeTag tag + ".rar")
                        let unpack = Path.Combine(root, safeTag tag + ".unpack")

                        // A complete archive left by an earlier try is not fetched again.
                        let have = File.Exists(archive) && r.RarSize > 0L && FileInfo(archive).Length = r.RarSize

                        if not have then
                            report (sprintf "Downloading OptiScaler %s..." tag)

                            downloadTo r.RarUrl archive r.RarSize (fun f ->
                                report (sprintf "Downloading OptiScaler %s... %d%%" tag (int (f * 100.0))))

                        report (sprintf "Unpacking OptiScaler %s..." tag)
                        if Directory.Exists(unpack) then Directory.Delete(unpack, true)
                        Directory.CreateDirectory(unpack) |> ignore
                        let rootFull = Path.GetFullPath(unpack) + "\\"

                        /// Where an entry goes; None for anything that would land outside the folder.
                        let targetOf (key: string) =
                            let relative = key.Replace('/', '\\').TrimStart('\\')
                            let target = Path.GetFullPath(Path.Combine(unpack, relative))
                            if target.StartsWith(rootFull, StringComparison.OrdinalIgnoreCase) then Some target else None

                        (
                            use rar = SharpCompress.Archives.Rar.RarArchive.OpenArchive(archive)

                            if rar.IsSolid then
                                // A solid archive can only be read front to back.
                                use reader = rar.ExtractAllEntries()

                                while reader.MoveToNextEntry() do
                                    if not reader.Entry.IsDirectory then
                                        match targetOf reader.Entry.Key with
                                        | Some target ->
                                            Directory.CreateDirectory(Path.GetDirectoryName(target)) |> ignore
                                            use output = File.Create(target)
                                            reader.WriteEntryTo(output)
                                        | None -> ()
                            else
                                for entry in rar.Entries do
                                    if not entry.IsDirectory then
                                        match targetOf entry.Key with
                                        | Some target ->
                                            Directory.CreateDirectory(Path.GetDirectoryName(target)) |> ignore
                                            use input = entry.OpenEntryStream()
                                            use output = File.Create(target)
                                            input.CopyTo(output)
                                        | None -> ()
                        )

                        match findPayloadRoot unpack with
                        | None ->
                            Directory.Delete(unpack, true)
                            Error(sprintf "The OptiScaler %s archive has no OptiScaler.dll." tag)
                        | Some found ->
                            let final = payloadDir tag
                            if Directory.Exists(final) then Directory.Delete(final, true)
                            Directory.Move(found, final)
                            if Directory.Exists(unpack) then Directory.Delete(unpack, true)
                            try File.Delete(archive) with _ -> ()
                            payloadsChanged.Trigger()
                            Ok final
            with ex ->
                Error("Could not get OptiScaler " + tag + ": " + ex.Message)
        finally
            downloadLock.Release() |> ignore

    let deletePayload (tag: string) =
        try
            let d = payloadDir tag
            if Directory.Exists(d) then Directory.Delete(d, true)
            payloadsChanged.Trigger()
        with _ ->
            ()

    // =====================================================================
    // APP VERSIONS (.exe) - portable: one file, named with its version
    // =====================================================================
    /// Downloads that version of the app beside the running one, starts it and
    /// tells it to remove this file once this process has gone.
    let switchApp (r: Release) (report: string -> unit) : Result<unit, string> =
        try
            let current = Environment.ProcessPath
            let dir = Path.GetDirectoryName(current)
            // Always the portable build's own name: GitHub turns the spaces of an
            // uploaded name into dots.
            let name = sprintf "NODIX OptiScaler %s.exe" r.Tag
            let target = Path.Combine(dir, name)

            if String.Equals(target, current, StringComparison.OrdinalIgnoreCase) then
                Error "That version is the one running."
            else
                report (sprintf "Downloading NODIX OptiScaler %s..." r.Tag)

                downloadTo r.ExeUrl target r.ExeSize (fun f ->
                    report (sprintf "Downloading NODIX OptiScaler %s... %d%%" r.Tag (int (f * 100.0))))

                let psi = ProcessStartInfo(target, UseShellExecute = false, WorkingDirectory = dir)
                psi.ArgumentList.Add("--replace")
                psi.ArgumentList.Add(current)
                psi.ArgumentList.Add(string Environment.ProcessId)
                Process.Start(psi) |> ignore
                Ok()
        with ex ->
            Error("Could not get that version: " + ex.Message)

    /// Started with --replace <old exe> <old pid>: once that process is gone, the
    /// old file goes, so the folder keeps one copy of the app.
    let finishSwitch (argv: string[]) =
        try
            let i = Array.IndexOf(argv, "--replace")

            if i >= 0 && i + 1 < argv.Length then
                let old = argv.[i + 1]
                let pid = if i + 2 < argv.Length then (match Int32.TryParse(argv.[i + 2]) with | true, p -> p | _ -> 0) else 0
                let self = Environment.ProcessPath

                let isApp =
                    (Path.GetFileName(old).StartsWith("NODIX OptiScaler", StringComparison.OrdinalIgnoreCase)
                     || Path.GetFileName(old).StartsWith("NODIX.OptiScaler", StringComparison.OrdinalIgnoreCase))
                    && old.EndsWith(".exe", StringComparison.OrdinalIgnoreCase)
                    && not (String.Equals(old, self, StringComparison.OrdinalIgnoreCase))

                if isApp then
                    Tasks.Task.Run(fun () ->
                        try
                            if pid > 0 then
                                try Process.GetProcessById(pid).WaitForExit(20000) |> ignore with _ -> ()

                            for _ in 1..20 do
                                if File.Exists(old) then
                                    try File.Delete(old) with _ -> Thread.Sleep(500)
                        with _ ->
                            ())
                    |> ignore
        with _ ->
            ()
