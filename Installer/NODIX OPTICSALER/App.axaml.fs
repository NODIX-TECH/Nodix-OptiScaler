namespace NODIX_OPTICSALER

open Avalonia
open Avalonia.Controls.ApplicationLifetimes
open Avalonia.Data.Core
open Avalonia.Data.Core.Plugins
open Avalonia.Markup.Xaml
open NODIX_OPTICSALER.ViewModels
open NODIX_OPTICSALER.Views

type App() =
    inherit Application()

    override this.Initialize() =
            AvaloniaXamlLoader.Load(this)

    override this.OnFrameworkInitializationCompleted() =
        match this.ApplicationLifetime with
        | :? IClassicDesktopStyleApplicationLifetime as desktop ->
             let vm = MainViewModel()
             desktop.MainWindow <- MainWindow(DataContext = vm)
             vm.Start()
        | _ -> ()

        base.OnFrameworkInitializationCompleted()
