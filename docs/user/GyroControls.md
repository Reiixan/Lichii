# Getting Gyro/Motion Controls Working on Steam Deck

Use this guide when you want to use the Steam Deck's built-in gyro for motion controls in Lichii.

## Steam Deck

### Prerequisites

- Steam Deck with Lichii configured
- Internet access to install [SteamDeckGyroDSU](https://github.com/kmicki/SteamDeckGyroDSU/releases)

### Steps

1. Switch to Steam Deck Desktop Mode.
2. Install [SteamDeckGyroDSU](https://github.com/kmicki/SteamDeckGyroDSU/releases) (manually following its README, or via EmuDeck's *3rd Party Tools > Gyroscope*).
3. Reboot the Steam Deck after installation completes.
4. Return to Desktop Mode and open your Lichii configuration directory (`~/.config/lichii`, or your portable `user/config` directory).
5. Open `qt-config.ini` in a text editor and find the `player_0_motionleft=` entry.
6. Replace its value with:
   ```ini
   player_0_motionleft="motion:0,pad:0,port:26760,guid:0000000000000000000000007f000001,engine:cemuhookudp"
   ```
7. Save the file, launch Lichii, and test motion controls in a compatible game.
