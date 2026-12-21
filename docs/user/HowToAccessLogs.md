# How to Access Logs

Use this when you need to review the logs to determine an issue or provide them to a Lichii maintainer.

**[See here](https://evilperson1337.notion.site/How-to-Access-Logs-2b057c2edaf68105a281fe1688a332d4) for an illustrated guide.**

---

## Pre-Requisites

- Lichii installed and run at least once

---

## Steps

###  Windows

*By default the Lichii folder is stored in your AppData `C:\Users\<USER>\AppData\Roaming\lichii` (`%APPDATA%\lichii`) and the logs are in its `log` folder, or in the local **user** folder if you have a portable installation.*

<aside>

1. Open the log folder. If Lichii is running, go to *File > Open Lichii Folders > Log Folder* and a Windows explorer window will appear. If Lichii is closed, open the default path in your file manager instead, which does not start a new log: `%APPDATA%\lichii\log` (`C:\Users\<USER>\AppData\Roaming\lichii\log`), or the `log` folder inside the local **user** folder if you have a portable installation.
2. Find your log. If the session you need is the one running now, or the last one before you closed Lichii, it is `eden_log.txt`. If you have launched Lichii since then, it is now `eden_log.txt.old.txt`.
3. Copy the log you need somewhere safe before you launch Lichii again, because each launch moves `eden_log.txt` to `eden_log.txt.old.txt` and overwrites the previous `.old.txt`.
</aside>

### Linux and Steam Deck

*By default the Lichii folder is stored in `~/.local/share/lichii` (on a Steam Deck, `/home/deck/.local/share/lichii`) and the logs are in its `log` folder, or in the local **user** folder if you have a portable installation. If `XDG_DATA_HOME` is set, the folder is `lichii` under it instead.*

<aside>

1. Open the log folder. If Lichii is running, go to *File > Open Lichii Folders > Log Folder* and a file explorer window will appear. If Lichii is closed, open the default path in your file manager instead, which does not start a new log: `~/.local/share/lichii/log` (on a Steam Deck, `/home/deck/.local/share/lichii/log`), or the `log` folder inside the local **user** folder if you have a portable installation.
2. Find your log. If the session you need is the one running now, or the last one before you closed Lichii, it is `eden_log.txt`. If you have launched Lichii since then, it is now `eden_log.txt.old.txt`.
3. Copy the log you need somewhere safe before you launch Lichii again, because each launch moves `eden_log.txt` to `eden_log.txt.old.txt` and overwrites the previous `.old.txt`.
</aside>

### macOS

*By default the Lichii folder is `~/.local/share/lichii` and the logs are in its `log` folder, or in the local **user** folder if you have a portable installation.*

<aside>

1. Open the log folder. If Lichii is running, go to *File > Open Lichii Folders > Log Folder* and a Finder window will appear. If Lichii is closed, open the default path in your file manager instead, which does not start a new log: `~/.local/share/lichii/log`, or the `log` folder inside the local **user** folder if you have a portable installation.
2. Find your log. If the session you need is the one running now, or the last one before you closed Lichii, it is `eden_log.txt`. If you have launched Lichii since then, it is now `eden_log.txt.old.txt`.
3. Copy the log you need somewhere safe before you launch Lichii again, because each launch moves `eden_log.txt` to `eden_log.txt.old.txt` and overwrites the previous `.old.txt`.
</aside>

### Which file is which

Lichii starts a new log every time it launches. `eden_log.txt` is the current session and `eden_log.txt.old.txt` is the previous one, so copy the log you need before you launch Lichii again. If another copy of Lichii is already running, the new session writes to `eden_log_2.txt` instead (and `eden_log_3.txt` and so on for further copies on Linux and macOS), and each numbered log gets its own previous-session copy (`eden_log_2.txt.old.txt`, `eden_log_3.txt.old.txt`, and so on). Match the number to the log you need.

### Android

*Logs are stored in the application data, so you wouldn't be able to access the files directly without a rooted device.*

<aside>

1. Open the Eden application on your device.
2. Navigate to *Settings > Share Debug Logs.* You can either save it to your device or send it through some other manner supported by your device.
</aside>
