namespace NODIX_OPTICSALER.ViewModels

open System
open System.Collections.ObjectModel
open System.Diagnostics
open Avalonia.Threading
open CommunityToolkit.Mvvm.Input

/// One game on the Manual ring: where it stands, how big and how bright.
type RingItemViewModel(card: GameCardViewModel, onClick: RingItemViewModel -> unit) as this =
    inherit ViewModelBase()

    let mutable x = 0.0
    let mutable y = 0.0
    let mutable scale = 1.0
    let mutable w = 150.0
    let mutable h = 200.0
    let mutable opacity = 1.0
    let mutable z = 0
    let mutable isFront = false
    let clickCommand = RelayCommand(fun () -> onClick this)
    let coverHandler = Handler<unit>(fun _ _ -> this.CoverArrived())

    do card.CoverChanged.Publish.AddHandler(coverHandler)

    member _.Card = card

    /// Off the ring for good: the card no longer holds on to this item.
    member _.Detach() = card.CoverChanged.Publish.RemoveHandler(coverHandler)
    member val Index = 0 with get, set

    member this.X
        with get () = x
        and set (v: float) = this.SetProperty(&x, v) |> ignore

    member this.Y
        with get () = y
        and set (v: float) = this.SetProperty(&y, v) |> ignore

    member this.Scale
        with get () = scale
        and set (v: float) = this.SetProperty(&scale, v) |> ignore

    /// The card's real size on screen. It is laid out at this size (not scaled
    /// after drawing), so its cover is drawn sharp at any size.
    member this.W
        with get () = w
        and set (v: float) =
            let wasLarge = this.Large

            if this.SetProperty(&w, v) then
                this.RaisePropertyChanged("TextScale")
                if wasLarge <> this.Large then this.RaisePropertyChanged("Image")

    member this.H
        with get () = h
        and set (v: float) = this.SetProperty(&h, v) |> ignore

    /// The front card's name grows with the card (vector text stays sharp).
    member this.TextScale = max 1.0 (w / 150.0)

    member this.Opacity
        with get () = opacity
        and set (v: float) =
            let wasShown = this.IsShown

            if this.SetProperty(&opacity, v) && wasShown <> this.IsShown then
                this.RaisePropertyChanged("IsShown")
                this.RaisePropertyChanged("Image")

    member _.IsShown = opacity > 0.01

    /// The ring shares the Auto grid's cover; only a card drawn wider than
    /// that cover holds (the front card on a big window) reads the large one.
    member this.Large = w > 230.0

    member this.Image =
        if not this.IsShown then null
        elif this.Large then card.LargeImage
        else card.BannerImage

    member this.HasImage = card.HasBannerImage

    /// A cover that arrives from Steam after the card was drawn.
    member this.CoverArrived() =
        this.RaisePropertyChanged("Image")
        this.RaisePropertyChanged("HasImage")

    member this.Z
        with get () = z
        and set (v: int) = this.SetProperty(&z, v) |> ignore

    /// The card nearest the viewer: its title is shown, and a click opens it.
    member this.IsFront
        with get () = isFront
        and set (v: bool) = this.SetProperty(&isFront, v) |> ignore

    member _.ClickCommand = clickCommand

/// The Manual section: the games stand on a ring round the + card, which never
/// moves. It is drawn flat - each card is only placed, scaled and faded by where
/// it stands on the ring - so it reads as depth at no real 3D cost.
type ManualRingViewModel(openSheet: GameCardViewModel -> unit) as this =
    inherit ViewModelBase()

    /// At most this many cards stand on the ring at once; a longer list turns
    /// through them, the ones going round the back being swapped for the next.
    let slots = 12
    let cardWidth = 150.0
    let cardHeight = 200.0

    let items = ObservableCollection<RingItemViewModel>()
    let mutable width = 900.0
    let mutable height = 640.0
    let mutable offset = 0.0
    let mutable target = 0.0
    let timer = DispatcherTimer(Interval = TimeSpan.FromMilliseconds(16.0))

    /// The games the ring is to show (the search applied), and whether the
    /// ring has been built from them yet. It is built only while it is shown.
    let mutable cards: GameCardViewModel list = []
    let mutable dirty = true
    let mutable active = false

    /// The entry: 0 -> 1 when the section opens or the search changes. The
    /// front card comes first, the others in turn towards the back.
    let introLength = 0.55
    let introClock = Stopwatch()
    let mutable intro = 1.0

    let count () = items.Count

    let layout () =
        let n = count ()

        if n > 0 then
            let shown = min n slots
            let step = 2.0 * Math.PI / float shown
            // The ring is laid out as on the normal-size window, then the whole of
            // it - cards, gaps, radius - is scaled by k, so a big window shows the
            // same picture larger, the + card and the front card as far apart.
            let k = this.SizeScale
            let (rxBase, ryBase) = this.BaseRadii
            let cx = width / 2.0
            let cy = height / 2.0 + 14.0 * k
            let rx = rxBase * k
            let ry = ryBase * k
            let half = float shown / 2.0

            // Every slot of the ring is filled, the one at the back too. With more
            // games than slots, the window runs from -half to half-1 around the
            // front, so the back slot holds one card, and a card leaving the
            // window there fades while the next one fades in.
            let overflow = n > shown

            for item in items do
                // Where the card is on the list relative to the front, wrapped.
                let mutable d = (float item.Index - offset) % float n
                if d < -float n / 2.0 then d <- d + float n
                if d >= float n / 2.0 then d <- d - float n

                let shift = if overflow then d + 0.5 else 0.0
                let outside = overflow && abs shift > half

                if outside then
                    item.Opacity <- 0.0
                    item.IsFront <- false
                else
                    // This card's share of the entry: front first, back last.
                    let lag = (abs d / max 1.0 half) * 0.55
                    let t = max 0.0 (min 1.0 ((intro - lag) / 0.45))
                    let e = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t)
                    // Front of the ring = bottom centre (angle pi/2).
                    let angle = Math.PI / 2.0 + d * step
                    let depth = (Math.Sin(angle) + 1.0) / 2.0 // 0 back .. 1 front
                    let s = 0.5 + 0.5 * depth
                    let px = cx + rx * Math.Cos(angle)
                    let py = cy + ry * Math.Sin(angle) + (1.0 - e) * 22.0 * k
                    item.Scale <- s * k
                    // Whole pixels: a cover drawn on a half pixel is soft.
                    item.W <- Math.Round(cardWidth * s * k)
                    item.H <- Math.Round(cardHeight * s * k)
                    item.X <- Math.Round(px - item.W / 2.0)
                    item.Y <- Math.Round(py - item.H / 2.0)
                    let edge = if overflow then max 0.0 ((abs shift - (half - 0.5)) * 2.0) else 0.0
                    item.Opacity <- (0.4 + 0.6 * depth) * (1.0 - min 1.0 edge) * e
                    item.Z <- int (depth * 1000.0)
                    item.IsFront <- abs d < 0.5

    let detach () =
        for item in items do
            item.Detach()

    let rebuild () =
        detach ()
        items.Clear()
        let mutable i = 0

        for card in cards do
            let item = RingItemViewModel(card, (fun it -> this.Click(it)))
            item.Index <- i
            items.Add(item)
            i <- i + 1

        dirty <- false
        offset <- 0.0
        target <- 0.0
        layout ()
        this.RaisePropertyChanged("HasGames")
        this.RaisePropertyChanged("CountText")

    let startIntro () =
        intro <- 0.0
        introClock.Restart()
        layout ()
        if not timer.IsEnabled then timer.Start()

    do
        timer.Tick.Add(fun _ ->
            offset <- offset + (target - offset) * 0.16

            if abs (target - offset) < 0.001 then offset <- target

            if intro < 1.0 then
                intro <- min 1.0 (introClock.Elapsed.TotalSeconds / introLength)

            layout ()

            // Nothing moves any more: the timer stops, the app draws nothing.
            if offset = target && intro >= 1.0 then timer.Stop())

    member _.Items = items

    /// The games to stand on the ring (the search applied). Built at once
    /// while the ring is on screen, otherwise the next time it is opened.
    member _.SetCards(list: GameCardViewModel list) =
        cards <- list
        dirty <- true

        if active then
            rebuild ()
            startIntro ()

    /// The Manual section opened: the ring is built if it must be, then enters.
    member _.Activate() =
        active <- true
        if dirty then rebuild ()
        startIntro ()

    /// The Manual section closed: nothing on the ring moves in the background.
    member _.Deactivate() =
        active <- false
        timer.Stop()
        offset <- target
        intro <- 1.0
    member _.CardWidth = cardWidth
    member _.CardHeight = cardHeight
    member _.HasGames = items.Count > 0

    /// The badge over the ring: how many games there are, as not all fit on it.
    member _.CountText =
        let n = items.Count
        if n > slots then sprintf "%d games  ·  %d on the ring, turn it for the rest" n slots
        elif n = 1 then "1 game"
        else sprintf "%d games" n

    /// The ring's size on screen, from the view.
    member this.SetViewport(w: float, h: float) =
        if w > 0.0 && h > 0.0 then
            width <- w
            height <- h
            layout ()
            this.RaisePropertyChanged("OrbitWidth")
            this.RaisePropertyChanged("OrbitHeight")
            this.RaisePropertyChanged("SizeScale")
            this.RaisePropertyChanged("PlusScale")
            this.RaisePropertyChanged("OrbitMargin")

    /// Turns the ring by whole cards (wheel, arrows, drag).
    member _.Turn(cards: float) =
        if count () > 0 then
            target <- target + cards
            if not timer.IsEnabled then timer.Start()

    /// A drag turns the ring with the hand: the target follows it directly.
    member _.Drag(cards: float) =
        if count () > 0 then
            target <- target + cards
            if not timer.IsEnabled then timer.Start()

    /// The end of a drag settles on the nearest card.
    member _.Snap() =
        target <- Math.Round target
        if not timer.IsEnabled then timer.Start()

    /// Set by the view while a drag is under way, so letting go is not a click.
    member val SuppressClick = false with get, set

    /// The ring's orbit line, as drawn behind the cards.
    /// The ring's radii at normal size, for the space this panel has once
    /// divided by the scale (the ring is wide and flat: seen from just above).
    member this.BaseRadii =
        let k = this.SizeScale
        let bw = width / k
        let bh = height / k
        (max 220.0 (bw / 2.0 - cardWidth * 0.62), max 140.0 (bh / 2.0 - cardHeight * 0.5 - 18.0))

    member this.OrbitWidth = 2.0 * fst this.BaseRadii * this.SizeScale
    member this.OrbitHeight = 2.0 * snd this.BaseRadii * this.SizeScale

    /// The orbit is centred on the ring, which sits a little below the middle.
    member this.OrbitMargin = Avalonia.Thickness(0.0, 28.0 * this.SizeScale, 0.0, 0.0)

    /// The cards (and the + card) grow with the panel: a maximised window
    /// gets bigger cards, not the same small ones further apart.
    /// Bounded so the front card always clears the + card (which is 0.85 of it).
    /// How much bigger than the normal-size window (about 900 x 700 for the ring).
    member _.SizeScale = max 1.0 (min 2.2 (min (width / 900.0) (height / 700.0)))

    member this.PlusScale = this.SizeScale * 0.85

    /// A click on a card at the side brings it round to the front; a click on
    /// the front card opens its manual install.
    member this.Click(item: RingItemViewModel) =
        let n = count ()

        if n > 0 && not this.SuppressClick then
            let mutable d = (float item.Index - target) % float n
            if d < -float n / 2.0 then d <- d + float n
            if d >= float n / 2.0 then d <- d - float n

            if abs d < 0.5 then openSheet item.Card
            else this.Turn(Math.Round d)
