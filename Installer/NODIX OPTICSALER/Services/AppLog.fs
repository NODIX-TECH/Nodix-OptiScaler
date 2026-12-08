namespace NODIX_OPTICSALER.Services

open System
open System.IO
open System.Text.Json

/// The Log switch (HELP), off by default so nothing is written to the user's
/// disk: when it is off the app keeps no log and OptiScaler is installed with
/// LogToFile=false. When it is on, the app writes one small log (2 MB at most,
/// the older half dropped past that) and OptiScaler writes its own beside each game.
module AppLog =

    [<CLIMutable>]
    type Settings = { LogEnabled: bool }

    let private dataRoot () =
        let dir =
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "NODIX OptiScaler")

        Directory.CreateDirectory(dir) |> ignore
        dir

    let private settingsPath () = Path.Combine(dataRoot (), "settings.json")

    let logPath () = Path.Combine(dataRoot (), "Logs", "app.log")

    let private maxBytes = 2L * 1024L * 1024L
    let private gate = obj ()

    let private load () =
        try
            let p = settingsPath ()

            if File.Exists(p) then
                let o = JsonSerializerOptions(PropertyNameCaseInsensitive = true)
                let s = JsonSerializer.Deserialize<Settings>(File.ReadAllText(p), o)
                if isNull (box s) then false else s.LogEnabled
            else
                false
        with _ ->
            false

    let mutable private enabled = load ()

    /// Is the Log switch on.
    let isEnabled () = enabled

    let private append (line: string) =
        lock gate (fun () ->
            try
                let p = logPath ()
                Directory.CreateDirectory(Path.GetDirectoryName(p)) |> ignore

                // Past 2 MB the older half goes: the newest lines are what helps.
                let info = FileInfo(p)

                if info.Exists && info.Length > maxBytes then
                    let text = File.ReadAllText(p)
                    let cut = text.IndexOf('\n', text.Length / 2)
                    File.WriteAllText(p, (if cut > 0 then text.Substring(cut + 1) else ""))

                File.AppendAllText(p, sprintf "%s  %s%s" (DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss")) line Environment.NewLine)
            with _ ->
                ())

    /// One line in the app's log - only while Log is on.
    let write (line: string) =
        if enabled && not (String.IsNullOrWhiteSpace(line)) then append line

    /// The switch: saved at once. Turned on, the log starts with what the
    /// app is and where it runs (no user name, no machine name).
    let setEnabled (value: bool) =
        if value <> enabled then
            enabled <- value

            try
                File.WriteAllText(settingsPath (), JsonSerializer.Serialize({ LogEnabled = value }))
            with _ ->
                ()

            if value then
                let v = Reflection.Assembly.GetExecutingAssembly().GetName().Version
                append (sprintf "Log turned on - NODIX OptiScaler %d.%d.%d, %s, %s"
                            v.Major v.Minor (max 0 v.Build)
                            (Runtime.InteropServices.RuntimeInformation.OSDescription)
                            (if Environment.Is64BitOperatingSystem then "64-bit" else "32-bit"))
