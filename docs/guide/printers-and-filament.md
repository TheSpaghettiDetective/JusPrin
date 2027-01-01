<!-- ai-description: Read before telling the person how to add, connect, rename, remove or switch printers, or pick the plate type, filament or colour by hand: the header, the Printer menu, printer cards, Calibrate. -->

# Printers and filament

How to choose the printer and filament a project prints with, and how to add and manage your printers.

Names in bold are the words on screen. On a Mac the menus named here are in the menu bar. On Windows and Linux the **File** menu is the **File** button in the title bar, and the other menus are in the menu beside it.

<!-- ai: These are the by-hand steps. I can change printer and filament settings myself with my settings tools; adding and connecting a printer happens in the printer's own chat, which these steps open. -->

## The printer and filament in a project

The header of an open project shows the project's printer and its filament side by side, for example "Bambu Lab A1 mini · 0.4" and "PLA". With none chosen they read **Select printer** and **Select filament**. Click either one to open its menu.

![The printer and filament in the header of a project whose printer came with its file, so it is marked from the file](pictures/printers-and-filament/header-chip.png)

The printer's menu has:

- The printer's name and how it is connected, such as **Ready**, **Printing**, **Offline** or **Not connected**. Click it to open the printer's own window.
- **Nozzle**, the nozzle size the project is set up for. It cannot be changed here.
- **Plate**: click it to choose the plate type that is on the printer, such as a textured or a smooth plate. It is greyed out for a printer whose profile has only one plate type.
- **OTHER PRINTERS**: click one to slice the project for that printer instead.
- **Printer settings…**, **Ask AI about printer settings…**, **Calibrate…** and **Add a printer…**.

![The printer's menu, with the printer's state, Nozzle, Plate, the other printers and the settings commands](pictures/printers-and-filament/printer-menu.png)

Picking another printer or filament while the project has setting changes of its own drops those changes: the settings then follow the new printer's or filament's presets. JusPrin first saves a version of the project, so **Version history** in the **File** menu still has them, and the chat says which presets the settings now follow.

When a project file brought its own printer, the printer is marked **From the file · not one of your printers**.

## Choose the filament and its colour

Click the filament in the header. The menu has:

- **COLOUR**: click a colour to set the filament's colour. The + after them (**Other colour…**) opens a colour picker.
- **FILAMENTS FOR THIS PRINTER**: click one to print with it, or **Other filament…** to pick from all of them.
- **Use what's loaded on the printer…**, when the printer reports what is loaded in it.
- **Filament settings…**, **Ask AI about filament settings…** and **Calibrate this filament…**.

When you ask the AI for a filament that isn't in the menu yet, such as ASA for a part that will sit in the sun, it can add the profile the app has for this printer and says so in its reply. From then on that filament is in the menu too.

To print in two or more filaments, click **Add another filament to this print**. The menu then lists each filament by its number; click one to choose its filament and colour. To say which filament an object prints in, use **Change filament** in its menu in the Plates tab. A part of an object has the same item in its own menu there, so one part can print in another filament than the rest.

![The filament menu, with the colours, the filaments for this printer, and Add another filament to this print](pictures/printers-and-filament/filament-menu.png)

## The Printer menu

The **Printer** menu has the same commands for the open project: **Add a printer…**, **Printer settings…**, **Ask AI about printer settings…**, **Filament settings…**, **Ask AI about filament settings…** and **Calibrate…**. It works from Home too.

With no printer chosen yet, **Printer settings…** starts adding a printer instead, and **Calibrate…** is greyed out.

## Add a printer

1. On Home, click **+ Add printer** at the top of the printers, or choose **Add a printer…** in the **Printer** menu. A chat titled **Add a printer** opens.
2. Say which printer you have, in your own words, or pick it from a list: **Browse the full printer list** at the top of the chat opens a form that asks **Which printer?**, then **Which plate is on it?**, then **Which filaments do you print with?**. Tick every filament you use and click **Add printer**. The first one you tick is the filament in use; the others wait under the filament button at the top of the window once a project is open.
3. The printer is saved under its own name and shows on Home. You can add two printers of the same model; each gets a name of its own.

If you skipped choosing a printer the first time JusPrin started, it added **Generic printer**, a 250 mm Klipper printer. Add your own before you print. **Generic printer** stays in your printers until you remove it.

## Connect a printer

Connecting a printer lets JusPrin send prints to it and show how it is doing. JusPrin connects Bambu Lab printers, and printers it reaches at an address on your network, such as Klipper printers through Moonraker, OctoPrint, PrusaLink and Elegoo Link.

1. On Home, click **Connect…** on the printer's card, or open the card's menu (**Printer actions**) and choose **Connect…**.
2. The printer's chat asks for what it needs, such as its address. A Bambu Lab printer also needs its **Access code**, and a print host may need its **API key**. A Flashforge printer in LAN Only mode needs its **Serial number**, which JusPrin fills in when it finds the printer on your network, and its **Access code**; PrusaLink set up with a login needs its **User name** and **Password**, and Repetier needs the **Printer name on Repetier Server**. The chat asks for these in a form, and the printer is tested when you click **Connect**. What you type goes only to the printer, and stays on this computer.
3. **Help me find the code** explains where to find it on the printer.

A Bambu Lab printer needs Bambu's network plug-in. The chat says so when it is missing.

## Rename or remove a printer

Open the printer card's menu on Home (**Printer actions**):

- **Rename**, then type the new name under **Printer name** and click **Save**. A name cannot be empty, hold any of < > [ ] : / \ | ? * ", or be the name of another printer.
- **Remove printer…**, then **Remove**. The printer's own settings are deleted; your projects stay.
- **Printer settings…** and **Ask AI about printer settings…** open its settings.

![A printer card on Home with its menu open](pictures/printers-and-filament/printer-card-menu.png)

## Bring printers from another slicer

In the **Printer** menu choose **Import printers from JusPrin 1…**, or the item above it, which imports from the slicer JusPrin is built on. The printers come with their filaments and print settings, and the other program keeps its own copy. JusPrin offers the same the first time it starts, when it finds them on the computer.

## Calibrate a printer or a filament

Calibration prints a small test, such as a temperature tower, and then sets the printer or filament from what the test shows.

1. Choose **Calibrate…** in the printer's menu, the **Printer** menu or the printer card's menu on Home, or **Calibrate this filament…** in the filament's menu.
2. A question names the printer and filament. Click **Start**. The open project is saved and closed, and the test opens as a project of its own, with a chat that asks which test to print.

![The question asked before calibrating, naming the printer and the filament](pictures/printers-and-filament/calibrate-question.png)

Calibration needs AI. When it is not set up, the question offers **Set up AI…** instead of Start.
