namespace NODIX_OPTICSALER.Views

open System
open System.Runtime.CompilerServices
open Avalonia
open Avalonia.Controls
open Avalonia.Controls.Shapes
open Avalonia.Input
open Avalonia.Interactivity
open Avalonia.Markup.Xaml
open Avalonia.Media
open Avalonia.Platform.Storage
open Avalonia.Threading
open Avalonia.VisualTree
open NODIX_OPTICSALER.ViewModels

type MainWindow () as this =
    inherit Window ()

    // ---------------- the light behind the panels ----------------
    let mutable lightX = 0.0
    let mutable lightY = 0.0
    let mutable targetX = 0.0
    let mutable targetY = 0.0
    let mutable lightPlaced = false
    let mutable lightAlpha = 0.0
    let mutable pointerInside = false
    let mutable mouseLight: Ellipse = null
    // Moved by a transform, not Canvas.Left/Top: a move then costs a redraw of
    // the light alone, with no layout pass of the window behind it.
    let lightShift = TranslateTransform()
    let lightTimer = DispatcherTimer(Interval = TimeSpan.FromMilliseconds(16.0))

    // ---------------- the glow on the glass buttons ----------------
    // Each button's own brush, made once, then only its centre moves.
    let spotBrushes = ConditionalWeakTable<Border, RadialGradientBrush>()
    // The glow round the button as its style draws it, before it was moved.
    let baseShadows = ConditionalWeakTable<Border, StrongBox<BoxShadows>>()
    let mutable lastButton: Button = null

    // ---------------- the Manual ring's drag ----------------
    let mutable dragFrom: Point option = None
    let mutable dragMoved = 0.0

    let find' (button: Button) (name: string) : Border =
        button.GetVisualDescendants()
        |> Seq.tryPick (fun v ->
            match v with
            | :? Border as b when b.Name = name -> Some b
            | _ -> None)
        |> Option.defaultValue null

    // A button's Spot and Fill, looked up in its template once, not on every
    // mouse move (the walk through the visual tree was the costly part).
    let parts = ConditionalWeakTable<Button, Border[]>()

    let partOf (button: Button) (name: string) : Border =
        let pair =
            match parts.TryGetValue(button) with
            | true, p when p |> Array.forall (fun b -> not (isNull b) && not (isNull (b.GetVisualParent()))) -> p
            | _ ->
                let p = [| find' button "Spot"; find' button "Fill" |]
                parts.Remove(button) |> ignore
                if p |> Array.forall (fun b -> not (isNull b)) then parts.Add(button, p)
                p

        if name = "Spot" then pair.[0] else pair.[1]

    let glassButtonAt (source: obj) : Button =
        match source with
        | :? Visual as v ->
            Seq.append [ v ] (v.GetVisualAncestors())
            |> Seq.tryPick (fun a ->
                match a with
                | :? Button as b when b.Classes.Contains("Glass") -> Some b
                | _ -> None)
            |> Option.defaultValue null
        | _ -> null

    let restoreShadow (button: Button) =
        if not (isNull button) then
            let fill = partOf button "Fill"
            if not (isNull fill) then fill.ClearValue(Border.BoxShadowProperty)

    let moveSpot (button: Button) (p: Point) =
        let w = max 1.0 button.Bounds.Width
        let h = max 1.0 button.Bounds.Height
        let spot = partOf button "Spot"

        if not (isNull spot) then
            let brush =
                match spotBrushes.TryGetValue(spot) with
                | true, b -> b
                | _ ->
                    let b = RadialGradientBrush()
                    b.RadiusX <- RelativeScalar(max w h * 0.55, RelativeUnit.Absolute)
                    b.RadiusY <- RelativeScalar(max w h * 0.55, RelativeUnit.Absolute)
                    b.GradientStops.Add(GradientStop(Color.Parse("#66CFE8FF"), 0.0))
                    b.GradientStops.Add(GradientStop(Color.Parse("#228FC6FF"), 0.45))
                    b.GradientStops.Add(GradientStop(Color.Parse("#008FC6FF"), 1.0))
                    spotBrushes.Add(spot, b)
                    spot.Background <- b
                    b

            let at = RelativePoint(p.X, p.Y, RelativeUnit.Absolute)
            brush.Center <- at
            brush.GradientOrigin <- at

        // The glow round the button leans toward the pointer.
        let fill = partOf button "Fill"

        if not (isNull fill) then
            let baseBox =
                match baseShadows.TryGetValue(fill) with
                | true, b -> b
                | _ ->
                    fill.ClearValue(Border.BoxShadowProperty)
                    let b = StrongBox<BoxShadows>(fill.BoxShadow)
                    baseShadows.Add(fill, b)
                    b

            let shadows = baseBox.Value

            if shadows.Count > 0 then
                let s = shadows.[0]
                let dx = (p.X / w - 0.5) * 10.0
                let dy = (p.Y / h - 0.5) * 6.0
                fill.BoxShadow <- BoxShadows(BoxShadow(OffsetX = dx, OffsetY = dy, Blur = s.Blur, Spread = s.Spread, Color = s.Color))

    do
        this.InitializeComponent()

        mouseLight <- this.FindControl<Ellipse>("MouseLight")
        if not (isNull mouseLight) then mouseLight.RenderTransform <- lightShift

        // Eased: the light drifts after the mouse rather than sticking to it.
        // Full in the middle of the window, fading as it nears an edge.
        lightTimer.Tick.Add(fun _ ->
            if not (isNull mouseLight) then
                lightX <- lightX + (targetX - lightX) * 0.085
                lightY <- lightY + (targetY - lightY) * 0.085
                lightShift.X <- Math.Round(lightX - mouseLight.Width / 2.0)
                lightShift.Y <- Math.Round(lightY - mouseLight.Height / 2.0)

                let w = max 1.0 this.Bounds.Width
                let h = max 1.0 this.Bounds.Height
                let nx = abs (lightX / w - 0.5) * 2.0
                let ny = abs (lightY / h - 0.5) * 2.0
                let edge = min 1.0 (max nx ny)
                let wanted = if pointerInside then 0.9 * (1.0 - 0.8 * edge * edge) else 0.0
                lightAlpha <- lightAlpha + (wanted - lightAlpha) * 0.08
                mouseLight.Opacity <- lightAlpha

                if abs (targetX - lightX) < 0.5 && abs (targetY - lightY) < 0.5 && abs (wanted - lightAlpha) < 0.005 then
                    lightTimer.Stop())

        // Seen before any control handles it, so every button and card counts.
        this.AddHandler(
            InputElement.PointerMovedEvent,
            EventHandler<PointerEventArgs>(fun _ e ->
                let p = e.GetPosition(this)
                targetX <- p.X
                targetY <- p.Y

                if not lightPlaced then
                    lightPlaced <- true
                    lightX <- p.X
                    lightY <- p.Y

                pointerInside <- true
                if not lightTimer.IsEnabled then lightTimer.Start()

                let button = glassButtonAt e.Source

                if not (Object.ReferenceEquals(button, lastButton)) then
                    restoreShadow lastButton
                    lastButton <- button

                if not (isNull button) then
                    moveSpot button (e.GetPosition(button))),
            RoutingStrategies.Tunnel,
            true
        )

        // Another window in front (a game): the light fades and stops.
        this.Deactivated.Add(fun _ ->
            pointerInside <- false
            if not lightTimer.IsEnabled then lightTimer.Start())

        this.PointerExited.Add(fun _ ->
            restoreShadow lastButton
            lastButton <- null

            pointerInside <- false
            if not lightTimer.IsEnabled then lightTimer.Start())

        // A click anywhere outside a text box takes the caret out of it
        // (DLSS 5 MANAGER's fix): the search box no longer keeps the focus.
        this.AddHandler(
            InputElement.PointerPressedEvent,
            EventHandler<PointerPressedEventArgs>(fun _ e ->
                try
                    let focused = this.FocusManager.GetFocusedElement()

                    if focused :? TextBox then
                        let inside =
                            match e.Source with
                            | :? Visual as v -> Seq.append [ v ] (v.GetVisualAncestors()) |> Seq.exists (fun a -> a :? TextBox)
                            | _ -> false

                        if not inside then
                            let sink = this.FindControl<Control>("DummyFocusSink")
                            if not (isNull sink) then sink.Focus() |> ignore else this.Focus() |> ignore
                with _ ->
                    ()),
            RoutingStrategies.Tunnel
        )

        this.KeyDown.Add(fun e ->
            if e.Key = Key.Escape then
                match this.FocusManager.GetFocusedElement() with
                | :? TextBox ->
                    let sink = this.FindControl<Control>("DummyFocusSink")
                    if not (isNull sink) then sink.Focus() |> ignore
                | _ -> ())

        // The Manual ring turns with a drag. Seen before the cards handle the
        // press, so a drag that starts on a card still turns the ring.
        let ringHost () = this.FindControl<Control>("RingHost")

        let ringVm () =
            match this.DataContext with
            | :? MainViewModel as vm when vm.IsManual -> Some vm.Ring
            | _ -> None

        this.AddHandler(
            InputElement.PointerPressedEvent,
            EventHandler<PointerPressedEventArgs>(fun _ e ->
                let host = ringHost ()

                match ringVm () with
                | Some ring when not (isNull host) && e.GetCurrentPoint(host).Properties.IsLeftButtonPressed ->
                    let p = e.GetPosition(host)

                    if p.X >= 0.0 && p.Y >= 0.0 && p.X <= host.Bounds.Width && p.Y <= host.Bounds.Height then
                        dragFrom <- Some p
                        dragMoved <- 0.0
                        ring.SuppressClick <- false
                | _ -> ()),
            RoutingStrategies.Tunnel,
            true
        )

        this.AddHandler(
            InputElement.PointerMovedEvent,
            EventHandler<PointerEventArgs>(fun _ e ->
                match dragFrom, ringVm () with
                | Some from, Some ring ->
                    let host = ringHost ()
                    let p = e.GetPosition(host)
                    let dx = p.X - from.X
                    dragMoved <- dragMoved + abs dx

                    if dragMoved > 8.0 then
                        ring.SuppressClick <- true
                        ring.Drag(-dx / 140.0)

                    dragFrom <- Some p
                | _ -> ()),
            RoutingStrategies.Tunnel,
            true
        )

        this.AddHandler(
            InputElement.PointerReleasedEvent,
            EventHandler<PointerReleasedEventArgs>(fun _ e ->
                match dragFrom, ringVm () with
                | Some _, Some ring ->
                    dragFrom <- None

                    if dragMoved > 8.0 then
                        ring.Snap()
                        // The click that follows this release is not a click.
                        Dispatcher.UIThread.Post(fun () -> ring.SuppressClick <- false)
                | _ -> dragFrom <- None),
            RoutingStrategies.Tunnel,
            true
        )

    member private this.InitializeComponent() =
        AvaloniaXamlLoader.Load(this)

    // =====================================================================
    // WINDOW CHROME (the title bar is gone; the app draws its own buttons)
    // =====================================================================
    member this.OnDragAreaPointerPressed(sender: obj, e: PointerPressedEventArgs) =
        let point = e.GetCurrentPoint(this)

        if point.Properties.IsLeftButtonPressed then
            if e.ClickCount = 2 then this.ToggleMaximize()
            else this.BeginMoveDrag(e)

    member private this.ToggleMaximize() =
        this.WindowState <-
            if this.WindowState = WindowState.Maximized then WindowState.Normal else WindowState.Maximized

    member this.OnMinimizeClicked(sender: obj, e: RoutedEventArgs) =
        this.WindowState <- WindowState.Minimized

    member this.OnMaximizeClicked(sender: obj, e: RoutedEventArgs) = this.ToggleMaximize()

    member this.OnCloseClicked(sender: obj, e: RoutedEventArgs) = this.Close()

    // =====================================================================
    // CUSTOMIZE: the executable an install goes on
    // =====================================================================
    member this.OnPickExecutableClicked(sender: obj, e: RoutedEventArgs) =
        match this.DataContext with
        | :? MainViewModel as vm when vm.IsCustomizeOpen ->
            let sheet = vm.Customize
            let options = FilePickerOpenOptions()
            options.Title <- "Select the game executable (.exe)"
            options.AllowMultiple <- false
            let fileType = FilePickerFileType("Executable Files (*.exe)")
            fileType.Patterns <- [| "*.exe" |]
            options.FileTypeFilter <- [| fileType |]

            async {
                let! files = this.StorageProvider.OpenFilePickerAsync(options) |> Async.AwaitTask

                if not (isNull files) && files.Count > 0 then
                    sheet.SetExecutable(files.[0].Path.LocalPath)
            }
            |> Async.StartImmediate
        | _ -> ()

    member this.OnResetExecutableClicked(sender: obj, e: RoutedEventArgs) =
        match this.DataContext with
        | :? MainViewModel as vm when vm.IsCustomizeOpen -> vm.Customize.ResetExecutable()
        | _ -> ()

    // =====================================================================
    // GAME LIST (as DLSS 5 MANAGER: an exe, or a folder it searches)
    // =====================================================================
    member this.OnAddGameClicked(sender: obj, e: RoutedEventArgs) =
        match this.DataContext with
        // The + card let go of at the end of a drag of the ring: not a click.
        | :? MainViewModel as vm when vm.IsManual && vm.Ring.SuppressClick -> ()
        | _ ->

        let options = FilePickerOpenOptions()
        options.Title <- "Select the game executable (.exe)"
        options.AllowMultiple <- false
        let fileType = FilePickerFileType("Executable Files (*.exe)")
        fileType.Patterns <- [| "*.exe" |]
        options.FileTypeFilter <- [| fileType |]

        async {
            let! files = this.StorageProvider.OpenFilePickerAsync(options) |> Async.AwaitTask

            if not (isNull files) && files.Count > 0 then
                match this.DataContext with
                | :? MainViewModel as vm -> vm.AddGameExecutable(files.[0].Path.LocalPath)
                | _ -> ()
        }
        |> Async.StartImmediate

    member this.OnAddFolderClicked(sender: obj, e: RoutedEventArgs) =
        let options = FolderPickerOpenOptions()
        options.Title <- "Select a game folder, or a folder of games"
        options.AllowMultiple <- false

        async {
            let! folders = this.StorageProvider.OpenFolderPickerAsync(options) |> Async.AwaitTask

            if not (isNull folders) && folders.Count > 0 then
                match this.DataContext with
                | :? MainViewModel as vm -> vm.AddGameFolder(folders.[0].Path.LocalPath)
                | _ -> ()
        }
        |> Async.StartImmediate

    // =====================================================================
    // MANUAL RING
    // =====================================================================
    member this.OnRingSizeChanged(sender: obj, e: SizeChangedEventArgs) =
        match this.DataContext with
        | :? MainViewModel as vm -> vm.Ring.SetViewport(e.NewSize.Width, e.NewSize.Height)
        | _ -> ()

    member this.OnRingWheel(sender: obj, e: PointerWheelEventArgs) =
        match this.DataContext with
        | :? MainViewModel as vm ->
            let d = if abs e.Delta.Y >= abs e.Delta.X then e.Delta.Y else e.Delta.X
            if d <> 0.0 then vm.Ring.Turn(if d > 0.0 then -1.0 else 1.0)
            e.Handled <- true
        | _ -> ()

    member this.OnRingKeyDown(sender: obj, e: KeyEventArgs) =
        match this.DataContext with
        | :? MainViewModel as vm ->
            match e.Key with
            | Key.Left -> vm.Ring.Turn(-1.0); e.Handled <- true
            | Key.Right -> vm.Ring.Turn(1.0); e.Handled <- true
            | _ -> ()
        | _ -> ()

    // =====================================================================
    // MANUAL SHEET: files of the user's own
    // =====================================================================
    member this.OnAddExtraFilesClicked(sender: obj, e: RoutedEventArgs) =
        match this.DataContext with
        | :? MainViewModel as vm when vm.IsCustomizeOpen ->
            let sheet = vm.Customize
            let options = FilePickerOpenOptions()
            options.Title <- "Select the files to put beside the game's executable"
            options.AllowMultiple <- true

            async {
                let! files = this.StorageProvider.OpenFilePickerAsync(options) |> Async.AwaitTask

                if not (isNull files) && files.Count > 0 then
                    sheet.AddExtraFiles([ for f in files -> f.Path.LocalPath ])
            }
            |> Async.StartImmediate
        | _ -> ()
