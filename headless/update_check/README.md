# Update check and self-update

These files are the PS5 Native App Boilerplate's (`examples/update-check` and
`examples/self-update`, boilerplate commit 2966cac), with the changes below.

The app's updates are the releases of one GitHub repository, named in one place:
`UPDATE_CHECK_REPO_OWNER` and `UPDATE_CHECK_REPO_NAME` in `update_check.h`.
Nothing else is asked about updates.

## The check

One choice for the console, Settings > Updates > Update channel
(`UPDATE_CHECK_DEFAULT_CHANNEL` in `update_check.h`: Beta for now):

- **Beta**: `GET .../releases?per_page=10`; the highest version among them that
  can be installed, pre-release or not. Drafts and broken entries are passed over.
- **Stable**: `GET .../releases/latest`, the newest release not marked as a
  pre-release.

Stable is shown but cannot be chosen ("Not available yet") until the repository
has had such a release. On Beta, each check also asks `/releases/latest` (with
its own kept answer and ETag, `update-check.cache.stable`, and the same three
hours) until there is one; that is remembered (`update-stable`), Stable can be
chosen from then on, and the app says once "A stable version is available". On
Stable with no release (taken down since) the app says "No stable version yet"
and offers nothing.

An older version than the installed one is never offered.

It runs every time the app opens, on a thread of its own, when the channel
changes, and from **Check for updates now**. Coming back from a game it asks
GitHub only when the last request for that channel is three hours old, and
otherwise reads the kept answer. The answer is kept with its channel, ETag and
times (`update-check.cache`); the next request sends `If-None-Match`. The
requests carry `Accept: application/vnd.github+json` and the User-Agent
`homebrew-self-update/1`. No answer, HTTP 403/429 (the request limit) and other
errors are quiet. The log line `update check` says why nothing was offered.

## What a release has to look like

- not a draft (a pre-release is Beta only);
- tag `v1.000.060` or `1.000.060`, compared with `contentVersion` of
  `sce_sys/param.json`;
- exactly one asset named `Tengu-v1.000.060.zip`, with the tag's version
  (`tools/ci/make-dist.py` writes that name); other assets are ignored. Where the release also has `Tengu-update-v1.000.060.zip`,
  the same file under a second name, that one is taken: the downloads of the first are
  then those of people;
- the asset's `digest` (`sha256:...`, GitHub makes it), a size of at most 2 GiB,
  and a download address under
  `https://github.com/<owner>/<name>/releases/download/`.

Anything else is not offered. The release's text is shown under What's new as
plain lines, cut at 4,000 characters.

The download goes to github.com and, after its redirect, to
release-assets.githubusercontent.com only; size and SHA-256 are checked by the
app and again by the helper.

## Changes to the boilerplate's files

The check reads GitHub as above (the boilerplate's reads a signed catalogue).
`self_update_ps5.c` takes the paths of the helper, of the app's `param.json`
and of the kept answer from `SELF_UPDATE_HELPER_PATH`,
`SELF_UPDATE_PARAM_PATH` and `SELF_UPDATE_CACHE_PATH` when they are defined.
Tengu defines them (`headless/CMakeLists.txt`, `eden_paths.h`,
`headless/update_notice.cpp`) because its folder is not `/app0` once it runs
with filesystem access.

`eden_paths.h` is Tengu's own. The helper the app sends to the
console's payload loader is in `headless/self_update_helper` (the boilerplate's
`examples/self-update-helper`). Three changes there: its Makefile's source
folders; `swap_entries` in `updater.cpp`, which moves aside only the entries
the release replaces (the boilerplate's helper replaces the whole folder;
Tengu's folder can hold the player's own files, `language.txt` or the
`assets/` folder of earlier versions with keys, firmware and games, which an
update must keep); and `mounted_source`, which takes the installed folder from
ShadowMountPlus's `/user/app/<TITLEID>/mount.lnk` (and refuses an image
install, `mount_img.lnk`) before scanning the usual folders.
