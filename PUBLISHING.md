# Publishing to GitHub (maintainer notes)

Nothing here has been run. Every step is done by the maintainer, signed in on this PC.

## What's needed first

- A GitHub account.
- **Either** the GitHub CLI (`winget install GitHub.cli`, then `gh auth login` and pick *GitHub.com → HTTPS → Login with a web browser*),
- **or** Git for Windows' Git Credential Manager: the first `git push` opens a browser sign-in. Then create the repository and the release on github.com yourself (steps B).

## 1. Build the player zip

```powershell
cd <path to this repository>
powershell -ExecutionPolicy Bypass -File tools\make_package.ps1 -Disc "D:\path\to\Sega Bass Fishing (USA).cue"
```

This makes `dist\SBF-PC-Setup.zip` and scans it: it must print `CLEAN`. `dist\` is ignored by git.

## 2A. With the GitHub CLI

```powershell
cd <path to this repository>
gh repo create sbf-pc --public --source . --remote origin --description "Sega Bass Fishing (Dreamcast) PC port - bring your own disc"
git push -u origin main
gh release create v1.0.0 dist\SBF-PC-Setup.zip --title "v1.0.0" --notes-file RELEASE_NOTES.md
```

## 2B. Without the CLI

1. On github.com: **New repository**, name `sbf-pc`. Leave it empty: no README, licence or .gitignore.
2. Push:
   ```powershell
   cd <path to this repository>
   git remote add origin https://github.com/<your-user>/sbf-pc.git
   git push -u origin main
   ```
3. On the repository page: **Releases → Draft a new release**. Tag `v1.0.0`, title `v1.0.0`, paste `RELEASE_NOTES.md` as the text, attach `dist\SBF-PC-Setup.zip`, then **Publish release**.

## Repository settings (after the first push)

- **Description:** `Sega Bass Fishing (Dreamcast) as a native Windows game: static recompilation, bring your own disc. Unofficial fan project.`
- **Topics:** `dreamcast`, `static-recompilation`, `recompilation`, `sega-bass-fishing`, `pc-port`, `sh4`, `powervr`, `retro-gaming`, `windows`, `sdl2`, `opengl`
- **Social preview:** go to Settings, then General, then Social preview, then Upload an image, and pick `docs/social-preview.png` (1280x640).
- With the CLI: `gh repo edit --description "..." --add-topic dreamcast,static-recompilation,recompilation,sega-bass-fishing,pc-port,sh4,powervr,retro-gaming,windows,sdl2,opengl`. The social preview can only be set on the website.

## Checks before publishing

- `python tools\scan_package.py . <your .cue>` prints CLEAN for the repository.
- The same for the unpacked `dist\SBF-PC-Setup` (make_package does this with `-Disc`).
- `git log` holds a single commit, and no file outside the repository is referenced.
- The local branch `pre-squash` holds the earlier work-in-progress history. It is never pushed (only `main` is). Delete it when you no longer need it: `git branch -D pre-squash`.
