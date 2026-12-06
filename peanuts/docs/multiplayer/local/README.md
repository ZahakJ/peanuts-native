# Peanuts Local: play together on the same Wi-Fi

Peanuts Local lets several devices play a game's local wireless mode together, the way two Switch consoles in one room do. Each player
has their own device, their own copy of the game and their own save. One device hosts a room, the others join it. The devices talk to
each other directly over the Wi-Fi (or one phone's hotspot); nothing goes over the internet and no account or server is involved.

It is not screen sharing: every device runs the game itself, and only the game's own network traffic goes between them.

Labels in bold are the words the app shows.

## What you need

- Two to eight devices that each run the game well on their own.
- The same game version on every device: the same base game and the same update, each built from its owner's own dump.
- The same mods, cheats and game variants (for example a 60 fps variant) on every device, or none on all of them. A device with
  different ones cannot join.
- All devices on the **same Wi-Fi**. Some networks keep devices apart (guest and public Wi-Fi often do); then turn on one phone's
  hotspot and connect the other devices to it.
- Each player's name: it is the name of the user you play as (Settings › **Users**), the same name the game shows above your kart or
  in its lobbies; Peanuts does not ask for another one. **Change** on the host page renames that user. Switch games show up to 10
  characters.

## Which games

A game gets a **Peanuts Local** tile on its page, after Graphics, Saves and the others, when its own code uses the console's local
wireless (nn::ldn). The tile opens **Play together**, which says **Tested** for games that were played this way, and **Not tested yet**
for the others.

| Game | Version | State |
|---|---|---|
| Mario Kart 8 Deluxe | 4.0.1 | Tested: two devices, a full race with each device as host once |

Using local wireless in its code does not always mean a game has a local multiplayer mode; such games do not get the tile.

## Host a room

1. On the game's page, tap **Peanuts Local**, then **Host a room**.
2. The sheet shows your name, the **Room code** in large letters and your address in small ones. Tell the others the code if their list
   does not show your room.
3. Tap **Start game**.
4. In the game, open its local play the way you would on a Switch (in Mario Kart 8 Deluxe: "Wireless Play", then "Create Room").

Keep your screen on while others play: when the host's game stops, the room closes for everyone. Nobody should leave the game for long:
a glance at another app is fine, but after about five seconds (another app, or the screen off) the game ends the connection and says so.

## Join a room

1. Start nothing yet. On the game's page, tap **Peanuts Local**, then **Join a room**.
2. **Rooms nearby** lists the rooms on your Wi-Fi with the host's name and how many play. Tap the host's room. A room you cannot join
   says why: **Other version**, **Different mods**, **Other game**, **Build first**, **Full**, or **Needs a newer Peanuts** /
   **Host needs to update Peanuts**.
3. If the room is not in the list, type the host's **Room code** (or their address) under **Join with code or address**, then
   **Join**.
4. In the game, open its local play and pick the host's session, as on a Switch.

If Peanuts cannot reach the room, it says **Couldn't reach the room** and offers **Try again** or **Start anyway** (the host may not
have opened the game's room yet).

## During the game: Players

The quick menu has a **Players** tab while you are in a room. It lists everyone, the host first and marked **Host**, your own row
marked **This device**. The host also sees the room code and can **Remove** a player; that player sees **Removed by the host.** and
can join again.

## When something goes wrong

| What you see | What to do |
|---|---|
| **No rooms on this Wi-Fi yet** | Check that every device is on the same Wi-Fi. Type the room code instead. If it still fails, use a phone's hotspot. |
| **Couldn't reach the room** | The same Wi-Fi for everyone; some networks keep devices apart. A phone's hotspot works. |
| **Other version** | Build the game from the same update on every device. |
| **Different mods** | Turn the same mods, cheats and variants on (or off) on every device, then start again. The list's check is an estimate; the room checks again when you join. |
| The game says the connection was lost | The host's screen went off, the host left, or the Wi-Fi dropped for about 10 seconds. Start the room again. |
| **The room is full (8 players).** | A room holds 8 players at most. |

## Limits

- Wi-Fi and hotspot only; no internet play yet.
- At most 8 players in a room.
- Cheats you switch on or off in the quick menu after the start are not checked between the devices.
- When the game page's **Link Play** is set for a game, it stays off for a game started from Play together.

## Privacy

The devices exchange only the game's local wireless traffic and a short room announcement on the Wi-Fi (the host's name, the game, its
version and mods as a fingerprint, the player count). Nothing is sent to the internet. Run logs you share with **Share log** do not
contain the devices' network addresses.

---

Peanuts Local is by [davdxpx](https://github.com/davdxpx).
