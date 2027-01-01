#GNU public license

#This program is free software; you can redistribute it and/or
 # modify it under the terms of the GNU General Public License
 # as published by the Free Software Foundation; either version 2
 # of the License, or (at your option) any later version.
 # 
 # This program is distributed in the hope that it will be useful,
 # but WITHOUT ANY WARRANTY; without even the implied warranty of
 # MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 # GNU General Public License for more details.
 # 
 # You should have received a copy of the GNU General Public License
 # along with this program; if not, write to the
 # Free Software Foundation, Inc.,
 # 51 Franklin Street, Fifth Floor,
 # Boston, MA  02110-1301, USA.

#Scripts for testing purposes
#alternative to tmix filter. Will enfuse/average the full content of a MLV file

#!/bin/bash
#the app says what it exported. The files in /tmp/mlvapp_path can already belong to a later export
case "$MLVAPP_EXPORT_KIND" in
sequence|plain) ;;
*)
echo "enfuse_average.command: MLVAPP_EXPORT_KIND is not set to sequence or plain, nothing was done"
exit 1
;;
esac

#the app hands over folders only after a tif sequence, and each of them lies directly in the output folder. Another list does
#not belong to this export. The file can name the folder of a later export, so it is only for a start by hand
output="${MLVAPP_OUTPUT_FOLDER:-$(cat /tmp/mlvapp_path/output_folder.txt)}"
while IFS= read -r folder
do
case "$folder" in
'') continue ;;
*/|*/.|*/..) ;;
/*) [ "$MLVAPP_EXPORT_KIND" = sequence ] && [ -n "$output" ] && [ "${folder%/*}" = "${output%/}" ] && continue ;;
*) [ "$MLVAPP_EXPORT_KIND" = sequence ] && continue ;;
esac
echo "enfuse_average.command: this folder is not one of the $MLVAPP_EXPORT_KIND export to $output, nothing was done: $folder"
exit 1
done <<< "$MLVAPP_TIFF_FOLDERS"

#the script of another user cannot be removed. Its folders do not belong to this export
rm -f /tmp/enfuse_average.command
if [ -e /tmp/enfuse_average.command ] || [ -L /tmp/enfuse_average.command ]
then
echo "nothing was done, this file is in the way: /tmp/enfuse_average.command"
exit 1
fi

#Terminal opens the generated script later and without the variables of the app, so it carries what it needs. A second start of
#enfuse_average before that replaces it, and the first export is then not averaged (EXPORT-SCRIPT-MARKER-PER-LAUNCH-1)
{
echo '#!/bin/bash'
echo "kind=$MLVAPP_EXPORT_KIND"
printf 'folders=%q\n' "$MLVAPP_TIFF_FOLDERS"
} > /tmp/enfuse_average.command
cat <<'EOF' >> /tmp/enfuse_average.command

open -a terminal

###########dependencies############
#homebrew
if ! [ -f "/usr/local/bin/brew" ]
then
printf '\e[8;16;85t'
printf '\e[3;410;100t'
clear
read -p $(tput bold)"homebrew is not installed would you like to install it?$(tput setaf 1)
(Y/N)?$(tput sgr0)
" choice || [ -n "$choice" ] || { echo "no answer, the input has ended. The script stops here"; exit 1; }
case "$choice" in 
  y|Y ) 
#!/bin/bash
clear
echo "Follow instructions in terminal window"
sleep 2
/usr/bin/ruby -e "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/master/install)"
if [ -f "/usr/local/bin/brew" ]
then
clear && echo "brew is intalled and ready for use"
else
clear && echo "brew did not install"
fi
sleep 2
;;
  n|N ) 
;;
  * ) 
echo "invalid selection, let´s start again"
sleep 1
. /tmp/enfuse_average.command
exit
;;
esac
fi

#hugin
if ! [ -f "/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack" ]
then
printf '\e[8;16;85t'
printf '\e[3;410;100t'
clear
echo $(tput bold)"
Checking for hugin, please wait..."
sleep 2
read -p $(tput bold)"hugin is not installed would you like to install it?$(tput setaf 1)
(Y/N)?$(tput sgr0)
" choice || [ -n "$choice" ] || { echo "no answer, the input has ended. The script stops here"; exit 1; }
case "$choice" in 
  y|Y ) 
#!/bin/bash
clear
echo "Follow instructions in terminal window"
sleep 2
/usr/local/bin/brew cask install hugin
if [ -f "/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack" ]
then
clear && echo "hugin is intalled and ready for use"
else
clear && echo "hugin did not install, let´s test reinstall"
/usr/local/bin/brew cask reinstall hugin
fi
if [ -f "/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack" ]
then
clear && echo "hugin is intalled and ready for use"
else
clear && echo "hugin did not install"
fi
sleep 2
;;
  n|N ) 
clear
;;
  * ) 
echo "invalid selection, let´s start again"
sleep 1
. /tmp/enfuse_average.command
exit
;;
esac
fi

#only works with tif files
if [ $kind = plain ] || [ -z "$folders" ]; then
clear
echo "This script only works with sequenced tif exports"
exit 0
fi

clear
echo "Enfused files will be placed outside the tif folder"
sleep 2

#actual script engine
#only the tif folders of this export. The list is not standard input, which the programs could read
while IFS= read -r folder <&3; do
  case "$folder" in
  /*) ;;
  '') continue ;;
#not a folder but a message of the app about one
  *) echo "$folder" ; continue ;;
  esac
  cd "$folder" || continue
#align images and rename
  rm fps
  /Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack -a aligned.tif *.tif
  /Applications/Hugin/tools_mac/enfuse -o "${PWD##*/}".tiff aligned.*
  mv "${PWD##*/}".tiff ../

done 3<<< "$folders"
EOF

chmod u=rwx /tmp/enfuse_average.command
sleep 1
open /tmp/enfuse_average.command



