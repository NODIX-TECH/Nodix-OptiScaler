namespace NODIX_OPTICSALER

open System
open Avalonia

module Program =

    [<CompiledName "BuildAvaloniaApp">] 
    let buildAvaloniaApp () = 
        AppBuilder
            .Configure<App>()
            .UsePlatformDetect()
            .WithInterFont()
#if DEBUG
            .WithDeveloperTools()
#endif
            .LogToTrace(areas = Array.empty)

    [<EntryPoint; STAThread>]
    let main argv =
        // Started by another build to take its place: that file goes once it has closed.
        NODIX_OPTICSALER.Services.Releases.finishSwitch argv

        // A crash, in the log (only while Log is on).
        AppDomain.CurrentDomain.UnhandledException.Add(fun e ->
            NODIX_OPTICSALER.Services.AppLog.write ("CRASH: " + string e.ExceptionObject))

        Threading.Tasks.TaskScheduler.UnobservedTaskException.Add(fun e ->
            NODIX_OPTICSALER.Services.AppLog.write ("Background error: " + string e.Exception))
        buildAvaloniaApp().StartWithClassicDesktopLifetime(argv)
