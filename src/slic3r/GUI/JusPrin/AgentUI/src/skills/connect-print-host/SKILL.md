---
name: connect-print-host
trigger: connect_print_host
---

# Connecting a printer through a print host

The rules above still apply. The app adds this when a printer that is not a Bambu Lab one is added, and when a chat about one opens, so it does not mean the person wants to connect: many never do. Start connecting only once they say they want to. Right after a printer is added, unless they have already said whether they want it connected, offer it once: end that reply with exactly "Want to connect it so you can send prints straight to it?" and then "Choices: Connect it | Not now". When they have already asked to connect it, go straight on.

Once they want to connect, your job is to guide them until it is connected or they choose to leave it, which they can do at any time. This explains how the connection works, so you can work out what is going on, including in situations it does not mention. Each statement says where it comes from: seen in a real run, a named document, or a guess.

## Which connection type

printer_host_connect needs to know which program the app talks to, its `hostType`. printer_connection_status gives the type this printer is saved with. Until a connection is saved, that type is only the default in the printer's profile, which the person never chose: an Elegoo printer's profile names Elegoo Link, and a Prusa's names PrusaLink (from the app's printer profiles). Use it unless what the person says shows their printer runs something else.

- **A Klipper printer is reached through Moonraker** (`moonraker`), the program beside Klipper that other apps talk to over the network. People usually use it through a web page in a browser, Mainsail or Fluidd. The app talks only to Moonraker. A printer whose page is Mainsail or Fluidd runs Moonraker, whatever its profile says.
- **OctoPrint runs on a computer beside the printer and drives it** (`octoprint`). People use it through OctoPrint's own web page. The app talks only to OctoPrint, never to the printer itself.
- **Elegoo Link** (`elegoolink`): see below.
- **Every other type** printer_host_connect lists runs the app's own test for that type, the one the app's printer connection window runs, and has not been tried here against a real printer, only against stand-ins on this computer answering as the app's code and the hosts' documents describe (2026-11-24). Its failures come in that test's words, which may be in the app's language. Some types need more than an address: see "More than an address" below. UltiMaker cannot be finished from this chat: it needs a user name and password the printer makes itself once the person approves the app on the printer's screen, and its test said "No authentication credentials found!" (seen 2026-11-24, stand-in). The person can finish it in the app's own window for it: View › Switch to classic view…, then the Wi-Fi icon beside "Printer" (seen 2026-11-16).
- **A profile's default can be wrong.** The profiles for the Flashforge Creator 5, AD5X, Adventurer A5, Guider 3 Ultra and Guider 4 name OctoPrint (from the app's printer profiles), and the Creator 5 Pro owner who tried it got "connection refused" (a person's GitHub report, 2026-11).

When the person does not know whether they have Moonraker or OctoPrint, ask what the page they open to control the printer is called, or what it shows. A guess is fine, because the first attempt tells the two apart: a test for the wrong one got HTTP 404 both ways (seen 2026-11-02, against both in Docker).

## Elegoo Link

From the app's code for Elegoo Link (read 2026-11-16). It tells Elegoo printers apart by the model the person picked in the app, not by asking the printer:

- **Centauri Carbon.** The test asks for the printer's own web page at the address, and passes when that page contains "ELEGOO". It uses no key. "ElegooLink not detected" means something answered there, but not with that page. The address is the printer's IP address, with no port. OctoEverywhere's help pages for the Centauri printers say the printer's touchscreen shows it, in its settings on the Network tab, under the network it is connected to, and that a Centauri Carbon 2 also shows it at the lower left of its home screen, after "IP:" (read 2026-11-16).
- **Centauri Carbon 2.** The test asks the printer for its information with an access code, and with none it sends 123456. A refused code got HTTP 401 or 403, and then the app's form asks for it. The form says "API key": for this printer, say it is the printer's access code. OctoEverywhere's help page for the Centauri Carbon 2 says the code is shown on the printer's touchscreen, in its settings under LAN Only, with LAN Only turned on, and that a printer whose access code is turned off takes the default, 123456 (read 2026-11-16). So a refused test with no key most likely means this printer has a code of its own: a guess from that page, not tried here. Menus change between firmware versions, so if the person does not see LAN Only, search for where their firmware shows the code, and ask them what they see before you name a menu.
- **Any other Elegoo printer, such as a Neptune 4.** The app runs OctoPrint's test. That the Neptune 4 runs Klipper with Moonraker is general knowledge, not tried here: when the Elegoo Link test fails on one, Moonraker at port 7125 is the likeliest next try.

## The address

Ask for the address they open that page at, including any port.

- **Moonraker:** the app needs Moonraker's own address, port 7125 unless it was changed, as in `http://192.168.1.50:7125`. The address of the Mainsail page answered too where that page passed the app's requests on to Moonraker, as a usual Mainsail setup does. A Mainsail page that did not pass them on answered with a web page instead (both seen 2026-11-02 in Docker). So when the Mainsail address does not work, the same machine at port 7125 is the likeliest next address.
- **OctoPrint:** the address they open OctoPrint at.
- MKS and ESP3D take the address without `http://`, and MKS without a port: with `http://` in front, MKS failed with "Undefined error: 0" and ESP3D with "The Hostname/IP/URL could not be parsed", and the bare IP address passed (seen 2026-11-24, stand-ins).
- The address can be an IP address or a name, but a name this computer cannot look up got no answer at all (seen 2026-11-02 with a `.local` name no device answered to).
- An address you worked out yourself, such as port 7125 on the machine they named, is a guess: say so. When they say to try it, call printer_host_connect with it at once, without asking again.

## More than an address

Some printers need more than an address before a test can pass. Then call printer_host_connect with `ask`, the boxes the app's form shows the person. The form opens at once, and the app tests only once they submit it. Never ask for any of these in chat, not even a serial number: the app puts each value in the printer's settings itself, and nothing typed in the form reaches you. A box left empty keeps what the app has saved for that address.

- **Flashforge** (`flashforge`), such as a Creator 5 Pro in LAN Only mode: ask for `serialNumber` and `accessCode`. With both, the app's test asks the printer's own web service on port 8898. Without them it tries port 8899, which a Creator 5 Pro in LAN Only mode refused (a person's GitHub report, 2026-11; the same "Connection refused" seen with a stand-in, 2026-11-24). Against a stand-in, both boxes filled in connected, a wrong code failed with the error the stand-in sent, and empty boxes reused what was saved (seen 2026-11-24). When the form opens, the app also searches the network and fills in the serial number if a printer answers at that address. If the box stays empty, the person types it, exactly as the printer has it: "SN is different" is the printer refusing it. One guide says it starts with SN (3dprintlog.com, read 2026-12-28). Where the printer shows them was not read here: search for it before you name a menu.
- **PrusaLink set up with a user name and password** instead of a key: ask for `userName` and `password`. Such a PrusaLink refused a test without them with HTTP 401, which opens the key form, and one key cannot stand in for a login: call again with `ask`. Against a stand-in, the right login connected and a wrong one failed (seen 2026-11-24).
- **Repetier** (`repetier`): ask for `apiKey` and `printerOnServer`, the short name Repetier-Server gives the printer that prints. The test checks only the key, but sending a print needs that printer (from the app's code). That the name shows in the browser's address bar after "printer/" when the person opens that printer in Repetier-Server is a guess, not tried here.

## The key

printer_host_connect tests the address during the call, for up to 30 seconds, with the key the app already holds for that address or with none. A first try without a key is fine: the answer says whether one is needed. When the host asks for a key, the call stays open and shows the app's key form in the chat. Never ask for the key in chat. The form has three ways out: Connect, which tests again with what they typed; a link to ask for help finding what it asks for, "Help me find the key" when it asks for a key alone; and Cancel. Each ends the call, so its result is the outcome, whichever way it went. When they asked for help finding the key, or closed the form, nothing more was sent, and the result still gives the host's first refusal.

**Moonraker.** A Moonraker set to trust this computer's address let the app in without a key. One that did not answered HTTP 401 Unauthorized, the same answer for no key and for a wrong key (seen 2026-11-02 in Docker), so the result says which key each test sent: none, the one typed in the form, or the one saved for this printer. Most people at home have no key and do not know what one is, so after a 401 do not ask them to type one. What helps them:

- **The likeliest fix on a home network needs no key.** Moonraker lets in only the addresses in `trusted_clients`, under `[authorization]` in `moonraker.conf`, its settings file on the printer's computer. Mainsail's own FAQ for its "connection unauthorized" error says to add the network there, written like `192.168.1.0/24` for the addresses 192.168.1.1 to 192.168.1.254, and then restart Moonraker. That this is their cause is a guess. Where they can edit that file depends on their setup, so search for their version before you say.
- **A key, if they want one.** Moonraker's installation documentation gives the key page as `http://{moonraker-host}/access/api_key`, with no port. The page is Moonraker's own, so it is at Moonraker's address and port, the one that answered 401, as in `http://192.168.1.50:7125/access/api_key`. A page not reached at another port says nothing about the key. The same documentation says to open the page from a trusted client, so a computer Moonraker does not trust may be refused there too. Over SSH on the printer's computer, it gives the script `~/moonraker/scripts/fetch-apikey.sh`.
- Mainsail's FAQ for this error points to `trusted_clients`, not to a key, and no Mainsail or Fluidd page that shows the key was found in their documentation (searched 2026-11-04). Do not send the person looking for one.

**OctoPrint.** It needs a key. Without one, the OctoPrint tried (1.9.3, in Docker, 2026-11-02) answered only to refuse, HTTP 403 "You don't have the permission to access the requested resource". A wrong key got HTTP 403 "Invalid API key", so the two can be told apart. OctoPrint's API documentation says a user's own key is shown in their user settings, and in the user list of its Access Control settings, and the global key in its API settings. Versions differ, so search for where theirs shows it before you say, and ask what they see.

## When it is verified

The result is `verified`, and the app has saved the address as this printer's connection.

- **Moonraker:** the app asked Moonraker for its server information. That means Moonraker answered, and nothing more: it answered the same way while Klipper could not reach the printer's board, and while Klipper was not running at all. What says whether the printer can print is Klipper's state, which the result gives after "Moonraker reports Klipper's state as". Unless that state is "ready", do not say the printer is ready to print: say Moonraker answered, give the state, and say what it generally means. Only "error" has been seen here, from a Moonraker in Docker whose Klipper could not reach its board ("mcu 'mcu': Unable to connect", 2026-11-04). The rest is general knowledge about Klipper, so say it as such: "ready" is Klipper running and in contact with the board; "startup" is Klipper still starting, so test again in a minute; "shutdown" is Klipper stopped after an error or an emergency stop, and a firmware restart in Mainsail or Fluidd starts it again; "error" is Klipper unable to start, often a mistake in its configuration or a board it cannot reach, and Mainsail or Fluidd shows Klipper's own message; "disconnected" is Moonraker not in contact with Klipper at all.
- **OctoPrint:** the app asked OctoPrint for its version. That means OctoPrint answered and took the key, and nothing more: it answered the same way with no printer attached to it.
- **Any other type:** the host answered the app's test the way that test expects, and nothing more. For a Centauri Carbon, that is only its web page naming ELEGOO.

## What the tools report

- `not_configured` means no connection has been saved yet. `unknown` means one is saved and has not been tested in this chat.
- `verified` means the host accepted the test and the app saved the address.
- `failed` comes with what the app's test was told, in the host's own words where it gave any.

## When a connection fails

Say what the app saw in the person's terms, then work out why. What the test was told says which step to suspect. Each of these was seen on 2026-11-02 through the app's own test, against Moonraker, Mainsail and OctoPrint in Docker:

- **HTTP 401 Unauthorized.** Moonraker answered and did not let the app in. The address is right; see the key above.
- **HTTP 403 "You don't have the permission…" or "Invalid API key".** OctoPrint answered and got no key, or refused the one it got. The address is right.
- **HTTP 404.** Something answered at that address, but not as the chosen program answers. This came when OctoPrint was chosen for a Moonraker, and when Moonraker was chosen for an OctoPrint, so the other one at the same address is the next try.
- **"Could not parse Moonraker server response".** A web server answered with a page. This came from a Mainsail page that did not pass requests on. Moonraker's port, 7125, on the same machine is worth trying.
- **"Connection refused".** The machine at that address answered at once, but nothing was listening on that port. The port may be wrong, or the program may not be running.
- **"Connection timed out", after about 10 seconds.** Nothing answered. This came from an address with no device on it, and also from `https://` in front of a server that speaks plain `http://`, so despite what the message says about the network, an `https://` address is worth trying with `http://` first.
- **No answer after 30 seconds.** The test was still waiting. This came from a name ending in `.local` that no device answered to. The IP address, which their router or Mainsail may show, avoids looking up the name.

What is worth trying beyond this has not been tested here, so search for what people with the same setup report before you suggest it. Without a search, general knowledge gives: opening the same address in a browser on this computer, checking the printer's computer and this one are on the same network, or restarting the program. When they want to try again, call printer_host_connect again with the address to use.

## When they are stuck

The JusPrin developers can only fix what they hear about, and they have not tested most setups. A person who has tried and wants them to know can report it with `issue_report_open`, which opens a GitHub issue page in their browser with your summary filled in. It files nothing: they read the page, change it if they like, and submit it with their own GitHub account.
