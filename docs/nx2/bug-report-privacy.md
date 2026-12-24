# Privacy of bug reports

This is about the reports you make with **Ctrl+F12** or **Help → Report a Bug**.

## You decide what is sent

Lichii sends a report only after you press **Send**. When the panel opens, it asks the server how large a report may be, and that request holds only Lichii's version. You can save the ZIP on your PC instead. Some builds can only save.

## What is in a report

- the text you type
- if a game is running: a screenshot, and the game's images and shaders from that moment
- Lichii's logs, also from the last time you used it, with the names of folders, game files and mods
- your settings, and your PC's hardware and system
- what Lichii was doing, and its recent crashes

## A report is not anonymous

Lichii removes your PC's user name, your Lichii and profile names, room chat, and your Web Service and Multiplayer settings. It can miss something, a name can be visible in the screenshot, and the text you type is sent as it is. Your saves and keys are not included.

## Why we ask for it

To find and fix problems in Lichii.

## Who can see it

- Zortos runs the private report server. Only Lichii's maintainers can sign in to it.
- Reports go through Cloudflare, which sees your IP address. The report server doesn't store your address.
- A maintainer can send a summary of a problem to Capy, an AI coding service. It has the game, the Lichii build, the graphics card and driver, the system, the crash line and its call stack, each report's ID and time, and the first 300 characters you typed. It doesn't have the ZIP, the screenshot, your settings or the rest of the log. If the summary isn't enough, a maintainer can also give an AI tool parts of the report.

## How long we keep it

A report is deleted 90 days after it arrives. If the server runs out of space, the oldest ZIPs are deleted sooner. Your text and a short summary then stay until the 90 days are over. A summary that was already sent to Capy is not deleted with the report.

## How to delete a report

While a report is being sent, **Cancel** stops it and asks the server to delete what arrived. After that, Lichii can't delete it. Contact us with the report ID, which looks like LR-XXXX-XXXX. The latest ones are in **Settings → Diagnostics → Sent bug reports**.

## Your rights

Sending a report is your choice. You can ask us for a copy of your report or to delete it. You can also complain to your data protection authority. In the Netherlands, that is the Autoriteit Persoonsgegevens.

## Contact

Zortos: [github.com/zortos293](https://github.com/zortos293)
