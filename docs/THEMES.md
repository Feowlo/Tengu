# Launcher themes

The launcher's look is a theme. A theme is data: it gives a colour to every role the screens
use (the accent, a panel, a title, a row at rest, a switch's track...), the sizes of the type and
the speed of the motion. The screens never name a colour of their own; they ask the theme in use
for a role (`th().accent`, `th().panel`), so changing the theme changes the next frame.

## The theme and its accent

The launcher has one built-in theme, **Slate** (id `slate`: neutral glass, clean and still), so
the **Theme** row of Settings chooses a character's theme (below). With more than one built-in theme there is a row for it too, first under
**Settings > Appearance**.

**Accent color** (Settings > Appearance, shown with high contrast) sets the highlight colors of the theme: Silver (its own),
Ice, Rose, Amber, Mint, Lilac, Sky. It swaps the accent, its deep and pale ends, the ink drawn on
it and the light in the artwork.

The change shows at once and is saved in the settings file
(`config/eglantineps5.json` in the app's data folder, `/data/Tengu`):

```json
"launcher": { "theme": "slate", "accent": "" }
```

An empty accent is the theme's own. A missing `launcher` section, or a theme id this build does not
have, shows Slate; the other settings are read as they are. Earlier builds also had the themes
`eglantine` and `canopy`: an accent chosen there stays in the file and shows as the nearest one of
Slate's (Clay, Gold and Ember as Amber; Plum and Violet as Lilac; Steel and Ocean as Sky; Sage and
Teal as Mint; Sakura as Rose; Graphite as Silver). Ids are short: lowercase letters, digits and
`-`.

Slate sets its main roles (surfaces, accent, text) and leaves the rest (switch tracks, cover
placeholders, high-contrast panels, the home screen's smaller text) to mixes of those.

All of the launcher's artwork (the backdrop and the brand, from the photograph in `sce_sys/art/`)
and its sounds are the same whatever the colours. **High contrast** (Settings > Appearance) lies
over the theme with solid panels and an outlined highlight in its colours.

## The characters' themes

What Settings calls **Theme** lies over that: one for each character, kept as `"surfaces"` under `"launcher"` in the
profile's settings. It gives every colour itself; its style and the list are in [DESIGN-LANGUAGE.md](DESIGN-LANGUAGE.md).
High contrast draws solid panels in each. `PE_SURFACES` in the environment wins over the file.

## Adding a theme

1. Write a function in `headless/eglantineps5/pe/ui/theme.cpp` that fills a `Theme` (the roles
   are listed and described in `theme.hpp`): its id, name and one-line summary (marked with
   `TR()` so it can be translated), its main colours, then `derive_roles(t)` for the rest.
2. Add it to the `Store`'s list (after Slate, which stays first) and give it a list of accent
   presets in `presets_for`, its own colours first.
3. Run `python3 tools/launcher/strings.py extract` for the new summary, and
   `python3 tools/check-launcher-theme.py`.

`tools/check-launcher-theme.py` (part of the host checks in `tools/build-headless-host.sh`)
fails when a screen writes a colour as a number instead of naming a role (a QR code, dark on
white in every theme, is marked `theme: fixed`), when Slate is not the default, and when `theme.cpp`, built and run on the PC, leaves a role of a theme unset
or picks themes and accents other than `theme.hpp` says.

Not included: launcher packs loaded at run time (scripted layouts and artwork from a folder on
the console). Themes are built in.
