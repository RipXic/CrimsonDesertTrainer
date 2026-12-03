Crimson Desert Trainer 1.0.16 beta
================================

Single player only. Personal use. BETA.

This folder goes into the game's bin64 folder, next to xinput1_4.dll (see INSTALL.txt in the zip).
Start the game from Steam as usual: the game loads the trainer by itself.
In game press INSERT to open or close the trainer (controller: LB + D-pad Down). Settings > Panel key changes
the key, Settings > Language the language (lang\README.txt explains how to translate).

Back up your saves first: options that change your character (items, skills, mounts, forge)
end up in your save because the game saves them itself.
Saves: %LOCALAPPDATA%\Pearl Abyss\CD\save

No game file is changed. To remove the trainer, close the game and delete xinput1_4.dll and this
folder from bin64.

Files the trainer writes, all inside this folder:
  trainer.log            this game session's log
  loaded_mods.log        other mods xinput1_4.dll loaded at the last game start (see INSTALL.txt)
  logs\                  the last 20 sessions' logs
  logs\crashes\          the log of every game session that ended unexpectedly (kept)
  logs\reports\          trainer reports (Info > Create trainer report)
  backups\               copies of your saves, made at every game start
  config.json and the other .json files   options you switched on, edited values

Something not working? In the trainer open Info > "Create trainer report" and send the report
(it is also copied to your clipboard). Your user name and folders are removed from it.

No "Trainer ready" message and no trainer.log in this folder? Then the game did not load the
trainer. Check that xinput1_4.dll and this CrimsonTrainer folder are both directly in bin64
(not in a subfolder, and not in the game's top folder) and that antivirus did not remove
xinput1_4.dll. Still nothing: send trainer.log (if there is one), how you start the game and
your game version.

Official download: https://www.nexusmods.com/crimsondesert/mods/4558
Help and update news: https://discord.gg/ZwrWMdJfFW
Credits and third-party licenses: THIRD_PARTY_NOTICES.txt
