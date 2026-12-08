# NODIX OptiScaler - installer

The app that installs NODIX OptiScaler on games and removes it again. F# on .NET 8, Avalonia UI.

- **Auto** - finds the games (Steam, Epic Games, GOG Galaxy, repacks and standalone games, and folders you add), reads each
  game's API and architecture, and installs with one press.
- **Manual** - every OptiScaler setting picked before the first launch, and files of your own beside
  the game.
- **Downloads** - the OptiScaler versions and app versions from the GitHub releases, to install any of
  them or go back.
- Every file an install writes is recorded and every original it replaces is backed up, so
  **Uninstall** gives the game back exactly as it was.
- Another OptiScaler already on a game (red mark) is replaced on install and put back on uninstall;
  NODIX's own files are known by their details (CompanyName `NODIX TECH`).

## Building

Needs the **.NET 8 SDK** (Visual Studio 2022 with the .NET desktop workload, or the SDK alone).

```powershell
dotnet build "NODIX OPTICSALER/NODIX OPTICSALER.fsproj"
```

The portable app (one self-contained `.exe`, named with its version, in `dist`):

- Visual Studio: *Publish* with the `FolderProfile` profile, or
- `powershell -ExecutionPolicy Bypass -File publish.ps1`

The version is `<Version>` in `NODIX OPTICSALER/NODIX OPTICSALER.fsproj`.

## Settings a fork changes

- **Releases** - `Services/Releases.fs` (`owner`, `repo`): where the app looks for OptiScaler versions
  (a `.rar` asset) and app versions (an `.exe` asset).
- **Send log** - `Services/LogSender.fs`: the Discord webhook the HELP page's *Send log* posts to. It is
  empty here, which turns sending off; put your own webhook in your build.

## License

GPL-3.0, as the rest of this repository (see `../LICENSE`). The NODIX name and logo (`Assets`) identify
NODIX TECH's releases: a fork should use its own.
