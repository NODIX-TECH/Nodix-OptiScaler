namespace NODIX_OPTICSALER.Services

open System
open System.IO
open System.IO.Compression
open System.Net.Http
open System.Net.Http.Headers
open System.Text
open System.Text.Json
open System.Text.RegularExpressions
open Microsoft.Win32

/// HELP -> Send log: one .zip to the NODIX Discord support channel.
///
/// It holds what helps with a report and nothing else: the app's log, the
/// OptiScaler.log beside each game this app installed on (newest first), and a
/// short info file (app version, Windows, GPU and driver, the installs). The
/// user's folder (C:\Users\<name>) is written as %USERPROFILE% everywhere, so
/// no user name leaves the PC; the machine name is never read.
module LogSender =

    let private discord =
        "" // Your own Discord webhook URL goes here; empty = Send log is turned off.

    /// Debug builds only: NODIX_LOG_WEBHOOK points the sender at a test server.
    let private webhook =
#if DEBUG
        match Environment.GetEnvironmentVariable("NODIX_LOG_WEBHOOK") with
        | null
        | "" -> discord
        | url -> url
#else
        discord
#endif

    /// Discord takes 10 MB per message: the zip stays well under it.
    let private maxLogBytes = 1536 * 1024
    let private maxZipBytes = 8L * 1024L * 1024L
    let private maxGames = 6

    /// One send a minute, so a held-down button cannot flood the channel.
    let private minGap = TimeSpan.FromSeconds(60.0)
    let mutable private lastSent = DateTime.MinValue

    let private profile = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile)

    /// C:\Users\<name> -> %USERPROFILE%, in either slash and any case.
    let private scrub (text: string) =
        if String.IsNullOrEmpty(profile) then
            text
        else
            let back = Regex.Escape(profile)
            let fwd = Regex.Escape(profile.Replace('\\', '/'))
            let t = Regex.Replace(text, back, "%USERPROFILE%", RegexOptions.IgnoreCase)
            Regex.Replace(t, fwd, "%USERPROFILE%", RegexOptions.IgnoreCase)

    /// The end of a log (the newest lines), read even while the game holds it open.
    let private tail (path: string) =
        use fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite ||| FileShare.Delete)
        let start = max 0L (fs.Length - int64 maxLogBytes)
        fs.Seek(start, SeekOrigin.Begin) |> ignore
        use reader = new StreamReader(fs, Encoding.UTF8)
        let text = reader.ReadToEnd()
        if start > 0L then "[... older lines left out ...]" + Environment.NewLine + text else text

    let private gpus () =
        try
            use cls =
                Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}")

            if isNull cls then
                []
            else
                [ for name in cls.GetSubKeyNames() do
                      if Regex.IsMatch(name, @"^\d{4}$") then
                          use k = cls.OpenSubKey(name)

                          if not (isNull k) then
                              let desc = k.GetValue("DriverDesc")
                              let ver = k.GetValue("DriverVersion")
                              if not (isNull desc) then yield sprintf "%O (driver %O)" desc ver ]
                |> List.distinct
        with _ ->
            []

    let private info (records: OptiInstaller.InstallRecord list) =
        let sb = StringBuilder()
        let line (s: string) = sb.AppendLine(s) |> ignore
        line (sprintf "NODIX OptiScaler %s" (Releases.appVersionText ()))
        line (sprintf "Sent: %s (UTC)" (DateTime.UtcNow.ToString("yyyy-MM-dd HH:mm:ss")))
        line (sprintf "Windows: %s, %s" Runtime.InteropServices.RuntimeInformation.OSDescription
                  (if Environment.Is64BitOperatingSystem then "64-bit" else "32-bit"))
        line (sprintf "Log switch: %s" (if AppLog.isEnabled () then "on" else "off"))

        for g in gpus () do
            line ("GPU: " + g)

        line ""
        line (sprintf "Games with NODIX OptiScaler: %d" records.Length)

        for r in records do
            line (sprintf "- %s | OptiScaler %s | %s-bit %s | as %s | installed %s | %s"
                      r.GameTitle r.OptiVersion r.Arch (r.Api.ToUpperInvariant()) r.ProxyName r.InstalledAtUtc r.ExecutablePath)

        scrub (sb.ToString())

    /// The zip, and a one-line summary of what is in it.
    let private build () : byte[] * string =
        let records = OptiInstaller.installedRecords ()
        use ms = new MemoryStream()
        let mutable logs = 0

        do
            use zip = new ZipArchive(ms, ZipArchiveMode.Create, true)

            let add (name: string) (text: string) =
                let e = zip.CreateEntry(name, CompressionLevel.Optimal)
                use w = new StreamWriter(e.Open(), UTF8Encoding(false))
                w.Write(text)

            add "info.txt" (info records)

            let app = AppLog.logPath ()

            if File.Exists(app) then
                add "app.log" (scrub (tail app))
                logs <- logs + 1

            let mutable i = 0

            for r in records |> List.truncate maxGames do
                let log = Path.Combine(Path.GetDirectoryName(r.ExecutablePath), "OptiScaler.log")

                if File.Exists(log) then
                    i <- i + 1
                    let safe = Regex.Replace(r.GameTitle, @"[^A-Za-z0-9 _\-\.]", "").Trim()
                    add (sprintf "games/%02d %s/OptiScaler.log" i safe) (scrub (tail log))
                    logs <- logs + 1

        (ms.ToArray(), sprintf "%d log file(s), %d game(s) with NODIX OptiScaler" logs records.Length)

    /// Sends the log. Ok carries what was sent; Error says why not.
    let send () : Async<Result<string, string>> =
        async {
            let wait = minGap - (DateTime.UtcNow - lastSent)

            if String.IsNullOrWhiteSpace(webhook) then
                // A build from the published source carries no webhook of NODIX's.
                return Error "Sending logs is not set up in this build."
            elif wait > TimeSpan.Zero then
                return Error(sprintf "Sent a moment ago - wait %d s to send again." (int (Math.Ceiling wait.TotalSeconds)))
            else
                try
                    let (bytes, summary) = build ()

                    if int64 bytes.Length > maxZipBytes then
                        return Error "The logs are too big to send."
                    else
                        let stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss")
                        let fileName = sprintf "nodix-optiscaler-log-%s.zip" stamp

                        let message =
                            sprintf "**NODIX OptiScaler %s** log - %s - %s"
                                (Releases.appVersionText ())
                                Runtime.InteropServices.RuntimeInformation.OSDescription
                                summary

                        let payload =
                            JsonSerializer.Serialize(
                                {| content = message
                                   username = "NODIX OptiScaler"
                                   allowed_mentions = {| parse = Array.empty<string> |} |}
                            )

                        use http = new HttpClient(Timeout = TimeSpan.FromSeconds(60.0))
                        http.DefaultRequestHeaders.UserAgent.ParseAdd("NODIX-OptiScaler/" + Releases.appVersionText ())
                        // Field names quoted, the standard form Discord documents.
                        use form = new MultipartFormDataContent()
                        let json = new StringContent(payload, Encoding.UTF8, "application/json")
                        json.Headers.ContentDisposition <- ContentDispositionHeaderValue("form-data", Name = "\"payload_json\"")
                        form.Add(json)
                        let file = new ByteArrayContent(bytes)
                        file.Headers.ContentType <- MediaTypeHeaderValue("application/zip")
                        file.Headers.ContentDisposition <-
                            ContentDispositionHeaderValue("form-data", Name = "\"files[0]\"", FileName = "\"" + fileName + "\"")
                        form.Add(file)

                        let! response = http.PostAsync(webhook + "?wait=true", form) |> Async.AwaitTask

                        if response.IsSuccessStatusCode then
                            lastSent <- DateTime.UtcNow
                            AppLog.write "Log sent to NODIX support."
                            return Ok summary
                        else
                            let code = int response.StatusCode
                            return Error(
                                if code = 429 then "Discord is busy - try again in a minute."
                                else sprintf "Discord refused the log (%d)." code
                            )
                with ex ->
                    return Error("The log could not be sent: " + ex.Message)
        }
