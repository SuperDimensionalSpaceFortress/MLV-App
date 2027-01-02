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

#aliasing and grain cleaning script working through badass program hugin align_image_stack and enfuse
#the script uses 5 files to average/enfuse into one file then moves forward to the consecutive frame. Surrounded tifs are used. E.g tif1,tif2,tifinput,tif3,tif4
#final output is a high quality prores file

#the app says what it exported. The files in /tmp/mlvapp_path can already belong to a later export
case "$MLVAPP_EXPORT_KIND" in
sequence|plain) ;;
*)
echo "TIF_CLEAN.command: MLVAPP_EXPORT_KIND is not set to sequence or plain, nothing was done"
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
echo "TIF_CLEAN.command: this folder is not one of the $MLVAPP_EXPORT_KIND export to $output, nothing was done: $folder"
exit 1
done <<< "$MLVAPP_TIFF_FOLDERS"

#start clean
[ -f /tmp/TIFCLEAN ] && rm /tmp/TIFCLEAN
[ -f /tmp/TIF_CLEAN.command ] && rm /tmp/TIF_CLEAN.command

#!/bin/bash
cd "$output" || exit 1
#log
[ -f TIFCLEAN_LOG.txt ] && rm TIFCLEAN_LOG.txt
echo "$(date)" >> TIFCLEAN_LOG.txt
echo "##################TIF_CLEAN.command#####################" >> TIFCLEAN_LOG.txt
echo "" >> TIFCLEAN_LOG.txt
echo "###Checking for paths###" >> TIFCLEAN_LOG.txt
echo outputpath: "$output" >> TIFCLEAN_LOG.txt
echo applicationpath: "$(cat /tmp/mlvapp_path/app_path.txt)" >> TIFCLEAN_LOG.txt
echo "" >> TIFCLEAN_LOG.txt
echo "###Checking for dependencies###" >> TIFCLEAN_LOG.txt
if which brew >/dev/null; 
then
echo "brew: brew" >> TIFCLEAN_LOG.txt
else
echo "brew: MISSING!" >> TIFCLEAN_LOG.txt
fi
if [ -f "/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack" ]
then
echo "align_image_stack: /Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack" >> TIFCLEAN_LOG.txt
else
echo "align_image_stack: MISSING!" >> TIFCLEAN_LOG.txt
fi
if which exiftool >/dev/null; 
then
echo "exiftool: exiftool" >> TIFCLEAN_LOG.txt
else
echo "exiftool: MISSING!" >> TIFCLEAN_LOG.txt
fi
echo ""  >> TIFCLEAN_LOG.txt
echo "take note that if you run the script for the first time
dependencies will naturally be missing in this log file"  >> TIFCLEAN_LOG.txt

#work files of another user cannot be removed. Their list does not belong to this export
for leftover in /tmp/TIFCLEAN /tmp/TIF_CLEAN.command
do
if [ -e "$leftover" ] || [ -L "$leftover" ]
then
echo "nothing was done, this file is in the way: $leftover" >> TIFCLEAN_LOG.txt
exit 1
fi
done

#list files for multiprocessing
#first check for tif creation
if [ "$MLVAPP_EXPORT_KIND" = sequence ]
then
#only the tif folders of this export, never all folders with tif files. The commands below cannot handle the refused names
printf '%s\n' "$MLVAPP_TIFF_FOLDERS" | while IFS= read -r folder
do
case "$folder" in
/*) ;;
'') continue ;;
*)
#not a folder but a message of the app about one
echo "$folder" >> TIFCLEAN_LOG.txt
continue
;;
esac
case "${folder##*/}" in
*[[:space:].\*\?\[\\]*)
echo "not processed because of its name, its files are kept: $folder" >> TIFCLEAN_LOG.txt
continue
;;
esac
if [ -L "$folder" ]
then
echo "not processed because it is a link, its files are kept: $folder" >> TIFCLEAN_LOG.txt
continue
fi
if [ -n "$(find "$folder/" -maxdepth 1 -name '*.tif')" ]
then
printf '%s\n' "$folder"
fi
done | sort -u > /tmp/TIFCLEAN
if ! [ -s /tmp/TIFCLEAN ]
then
echo "this export wrote no tif folder that can be processed, nothing was done" >> TIFCLEAN_LOG.txt
fi
else
ls *.{MOV,mov,mp4,MP4,mkv,MKV,avi,AVI} >/dev/null 2>&1 > /tmp/TIFCLEAN
fi

#Terminal opens the generated script later and without the variables of the app, so it carries the kind and the output folder.
#The list stays in /tmp. A second start of TIF_CLEAN replaces it while a first one still works. When both exports wrote tif
#folders, the first one goes on in those of the second, also in another output folder (EXPORT-SCRIPT-MARKER-PER-LAUNCH-1)
{
echo '#!/bin/bash'
echo "kind=$MLVAPP_EXPORT_KIND"
printf 'out=%q\n' "$(pwd -P)"
} > /tmp/TIF_CLEAN.command
cat <<'EOF' >> /tmp/TIF_CLEAN.command
#the folders with a result. An array, because the name of the output folder can hold a line break. The first entry stays empty:
#bash 3.2 can stop at an array without one
finished=("")

#goes into the folder of the first item in the list $1. When that fails, the item must be left alone
enter_item() {
item="$(head -1 "$1")"
if [ $kind = sequence ]
then
case "$item" in
/*) cd "$item" && return 0 ;;
esac
else
folder="${item%%.*}"
case "$item" in
''|*[/[:space:]\*\?\[\\]*) ;;
*)
#a folder that cannot be listed can hold tif files. The movie moves only when the folder can be opened. ./ keeps cd out of
#CDPATH. -P resolves a link once, so all of it stays in one output folder, also when the link gets another target
if cd -P "$out" && { ! [ -e "./$folder" ] || { older="$(find "./$folder/" -maxdepth 1 -iname '*.tif')" && [ -z "$older" ]; }; }
then
mkdir -p "./$folder" && (cd "./$folder") && mv "./$item" "./$folder/" && cd "./$folder" && return 0
fi
;;
esac
fi
echo "not processed, its files are kept: $item"
return 1
}

###########dependencies############
#homebrew
if ! which brew >/dev/null; 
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
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
if which brew >/dev/null; 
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
. /tmp/TIF_CLEAN.command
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
brew cask install hugin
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
. /tmp/TIF_CLEAN.command
exit
;;
esac
fi

#exiftool
if ! which exiftool >/dev/null; 
then
printf '\e[8;16;85t'
printf '\e[3;410;100t'
clear
echo $(tput bold)"
Checking for exiftool, please wait..."
sleep 2
read -p $(tput bold)"exiftool is not installed would you like to install it?$(tput setaf 1)
(Y/N)?$(tput sgr0)
" choice || [ -n "$choice" ] || { echo "no answer, the input has ended. The script stops here"; exit 1; }
case "$choice" in 
  y|Y ) 
#!/bin/bash
clear
echo "Follow instructions in terminal window"
sleep 2
brew install exiftool
if which exiftool >/dev/null; 
then
clear && echo "exiftool is intalled and ready for use"
else
clear && echo "exiftool did not install"
fi
sleep 2
;;
  n|N ) 
clear
;;
  * ) 
echo "invalid selection, let´s start again"
sleep 1
. /tmp/TIF_CLEAN.command
exit
;;
esac
fi

while grep 'MOV\|mov\|mp4\|MP4\|mkv\|MKV\|avi\|AVI\|./' /tmp/TIFCLEAN; do
#enter output folder
#LOG
#log file
exec &> >(tee -a "$out"/TIFCLEAN_LOG.txt >&2 )
#build a temp folder only if it´s not a folder
if ! enter_item /tmp/TIFCLEAN
then
echo "$(tail -n +2 /tmp/TIFCLEAN)" > /tmp/TIFCLEAN
continue
fi
if [ $kind = plain ]
then
#spit out tif files
"$(cat /tmp/mlvapp_path/app_path.txt)"/ffmpeg -i $(cat /tmp/TIFCLEAN | head -1) -pix_fmt rgb24 %06d.tif
fi

#TIF_CLEAN.command starts here
#first 2 files
#1
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned_01.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned_01.tif0000.tif aligned_01.tif0000.tif aligned_01.tif0000.tif aligned_01.tif0000.tif aligned_01.tif0001.tif aligned_01.tif0002.tif aligned_01.tif0003.tif aligned_01.tif0004.tif && \
rm aligned_01.tif0000.tif aligned_01.tif0001.tif aligned_01.tif0002.tif aligned_01.tif0003.tif aligned_01.tif0004.tif 

mv $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1' | cut -d "." -f2 | cut -d "/" -f2).tiff $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1' | cut -d "." -f2 | cut -d "/" -f2).tif
cp $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1' | cut -d "." -f2 | cut -d "/" -f2).tif $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1' | cut -d "." -f2 | cut -d "/" -f2).tiff

#2
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned_02.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned_02.tif0000.tif aligned_02.tif0000.tif aligned_02.tif0000.tif aligned_02.tif0000.tif aligned_02.tif0001.tif aligned_02.tif0002.tif aligned_02.tif0003.tif aligned_02.tif0004.tif && \
rm aligned_02.tif0000.tif aligned_02.tif0001.tif aligned_02.tif0002.tif aligned_02.tif0003.tif aligned_02.tif0004.tif 

mv $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2' | cut -d "." -f2 | cut -d "/" -f2).tiff $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2' | cut -d "." -f2 | cut -d "/" -f2).tif
cp $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2' | cut -d "." -f2 | cut -d "/" -f2).tif $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2' | cut -d "." -f2 | cut -d "/" -f2).tiff

#let´s do the rest 
while grep 'tif' <<< $(find -s . -maxdepth 1 -iname '*.tif')
do
if ! (( $(find -s . -maxdepth 1 -name '*.tif' | wc -l) < 6 ))
then 
#1
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned.tif0000.tif aligned.tif0000.tif aligned.tif0000.tif aligned.tif0000.tif aligned.tif0001.tif aligned.tif0002.tif aligned.tif0003.tif aligned.tif0004.tif && \
rm aligned.tif0000.tif aligned.tif0001.tif aligned.tif0002.tif aligned.tif0003.tif aligned.tif0004.tif &


#2
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned2.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif aligned2.tif0004.tif && \
rm aligned2.tif0000.tif aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif aligned2.tif0004.tif &


#3
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned3.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned3.tif0000.tif aligned3.tif0000.tif aligned3.tif0000.tif aligned3.tif0000.tif  aligned3.tif0001.tif aligned3.tif0002.tif aligned3.tif0003.tif aligned3.tif0004.tif && \
rm aligned3.tif0000.tif aligned3.tif0001.tif aligned3.tif0002.tif aligned3.tif0003.tif aligned3.tif0004.tif &


#4
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned4.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 8') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned4.tif0000.tif aligned4.tif0000.tif aligned4.tif0000.tif aligned4.tif0000.tif aligned4.tif0001.tif aligned4.tif0002.tif aligned4.tif0003.tif aligned4.tif0004.tif && \
rm aligned4.tif0000.tif aligned4.tif0001.tif aligned4.tif0002.tif aligned4.tif0003.tif aligned4.tif0004.tif &


#5
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned5.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 8') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 9') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned5.tif0000.tif aligned5.tif0000.tif aligned5.tif0000.tif aligned5.tif0000.tif aligned5.tif0001.tif aligned5.tif0002.tif aligned5.tif0003.tif aligned5.tif0004.tif && \
rm aligned5.tif0000.tif aligned5.tif0001.tif aligned5.tif0002.tif aligned5.tif0003.tif aligned5.tif0004.tif &

#wait for jobs to end
    wait < <(jobs -p)

rm aligned*.tif

mv $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3' | cut -d "." -f2 | cut -d "/" -f2).tiff $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3' | cut -d "." -f2 | cut -d "/" -f2).tif
mv $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4' | cut -d "." -f2 | cut -d "/" -f2).tiff $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4' | cut -d "." -f2 | cut -d "/" -f2).tif
mv $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5' | cut -d "." -f2 | cut -d "/" -f2).tiff $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5' | cut -d "." -f2 | cut -d "/" -f2).tif
mv $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6' | cut -d "." -f2 | cut -d "/" -f2).tiff $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6' | cut -d "." -f2 | cut -d "/" -f2).tif
mv $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7' | cut -d "." -f2 | cut -d "/" -f2).tiff $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7' | cut -d "." -f2 | cut -d "/" -f2).tif


#2nd pass

#1
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned.tif0000.tif aligned.tif0000.tif aligned.tif0000.tif aligned.tif0000.tif aligned.tif0001.tif aligned.tif0002.tif aligned.tif0003.tif aligned.tif0004.tif && \
rm aligned.tif0000.tif aligned.tif0001.tif aligned.tif0002.tif aligned.tif0003.tif aligned.tif0004.tif &


#2
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned2.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif aligned2.tif0004.tif && \
rm aligned2.tif0000.tif aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif aligned2.tif0004.tif &


#3
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned3.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned3.tif0000.tif aligned3.tif0000.tif aligned3.tif0000.tif aligned3.tif0000.tif  aligned3.tif0001.tif aligned3.tif0002.tif aligned3.tif0003.tif aligned3.tif0004.tif && \
rm aligned3.tif0000.tif aligned3.tif0001.tif aligned3.tif0002.tif aligned3.tif0003.tif aligned3.tif0004.tif &


#4
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned4.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 8') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned4.tif0000.tif aligned4.tif0000.tif aligned4.tif0000.tif aligned4.tif0000.tif aligned4.tif0001.tif aligned4.tif0002.tif aligned4.tif0003.tif aligned4.tif0004.tif && \
rm aligned4.tif0000.tif aligned4.tif0001.tif aligned4.tif0002.tif aligned4.tif0003.tif aligned4.tif0004.tif &


#5
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned5.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 6') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 8') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 9') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 7' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned5.tif0000.tif aligned5.tif0000.tif aligned5.tif0000.tif aligned5.tif0000.tif aligned5.tif0001.tif aligned5.tif0002.tif aligned5.tif0003.tif aligned5.tif0004.tif && \
rm aligned5.tif0000.tif aligned5.tif0001.tif aligned5.tif0002.tif aligned5.tif0003.tif aligned5.tif0004.tif &

#wait for jobs to end
    wait < <(jobs -p)

rm aligned*.tif
rm $(find -s . -maxdepth 1 -name '*.tif' | head -5)

else

#last batch of files
num=$(find -s . -maxdepth 1 -name '*.tif' | wc -l)

if [ $num = 4 ]
then 
#1
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned2.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif \
aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif && \
rm aligned2.tif0000.tif aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif

#wait for jobs to end
    wait < <(jobs -p)
rm aligned*.tif
rm $(find -s . -maxdepth 1 -name '*.tif' | head -4)
fi

if [ $num = 5 ]
then 
#1
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 1') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned.tif0000.tif aligned.tif0000.tif aligned.tif0000.tif aligned.tif0000.tif aligned.tif0001.tif aligned.tif0002.tif aligned.tif0003.tif aligned.tif0004.tif && \
rm aligned.tif0000.tif aligned.tif0001.tif aligned.tif0002.tif aligned.tif0003.tif aligned.tif0004.tif &

#2
/Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack --use-given-order -a aligned2.tif \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 3') $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 2') \
$(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 5') \
&& /Applications/Hugin/tools_mac/enfuse -o $(find -s . -maxdepth 1 -iname '*.tif' | awk 'FNR == 4' | cut -d "." -f2 | cut -d "/" -f2).tiff \
aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0000.tif aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif && \
rm aligned2.tif0000.tif aligned2.tif0001.tif aligned2.tif0002.tif aligned2.tif0003.tif &

#wait for jobs to end
    wait < <(jobs -p)
rm aligned*.tif
rm $(find -s . -maxdepth 1 -name '*.tif' | head -5)
fi

#wait for jobs to end
    wait < <(jobs -p)

#last file
for i in *.tif ; 
do
    mv "$i" "${i/.tif}".tiff
done

if grep 'tif' <<< $(find -s . -maxdepth 1 -name '*.tif')
then
rm $(find -s . -maxdepth 1 -name '*.tif' | head -5)
fi
rm aligned*.tif
fi

done
#send the folder to a ffmpeg output list
if [ -n "$(find . -maxdepth 1 -name '*.tiff')" ]
then
#a folder that two movies share is encoded once. -ef compares the folders, because TAKE and take can be one folder
new=yes
for folder in "${finished[@]}"
do
if [ "$folder" -ef . ]
then
new=no
fi
done
if [ $new = yes ]
then
finished+=("$PWD")
fi
fi
#let´s go back
cd -
#enter the next file on the list
echo "$(tail -n +2 /tmp/TIFCLEAN)" > /tmp/TIFCLEAN
done


#only the folders that this script has worked on
for folder in "${finished[@]}"
do
if [ -z "$folder" ] || ! cd "$folder"
then
continue
fi
#check for audio
wav=
acodec=
if ! [ x"$("$(cat /tmp/mlvapp_path/app_path.txt)"/ffmpeg -i $(ls *.{MOV,mov,mp4,MP4,mkv,MKV,avi,AVI} | head -1) 2>&1 | grep Audio)" = x ]
then 
"$(cat /tmp/mlvapp_path/app_path.txt)"/ffmpeg -i $(ls *.{MOV,mov,mp4,MP4,mkv,MKV,avi,AVI} | head -1) -vn -acodec copy $(ls *.{MOV,mov,mp4,MP4,mkv,MKV,avi,AVI} | head -1 | cut -d "." -f1).wav
wav=$(printf "%s\n" -i $(ls *.{MOV,mov,mp4,MP4,mkv,MKV,avi,AVI} | head -1 | cut -d "." -f1).wav)
acodec=$(printf "%s\n" -c:v copy -c:a aac)
fi
#tif folders
if ls *.wav
then
wav=$(printf "%s\n" -i $(ls *.wav | awk 'FNR == 1'))
acodec=$(printf "%s\n" -c:v copy -c:a aac)
fi
if [ $kind = plain ]
then
"$(cat /tmp/mlvapp_path/app_path.txt)"/ffmpeg $wav -r $(exiftool $(ls *.{MOV,mov,mp4,MP4,mkv,MKV,avi,AVI} | head -1) | grep 'Video Frame Rate' | cut -d ":" -f2) -i %06d.tiff $acodec -vcodec prores -pix_fmt yuv422p10le ../"${PWD##*/}".mov
else
"$(cat /tmp/mlvapp_path/app_path.txt)"/ffmpeg $wav -r $(cat fps) -i "${PWD##*/}"_%06d.tiff $acodec -vcodec prores -pix_fmt yuv422p10le ../"${PWD##*/}".mov
fi
#the next check reads the name of the folder from this file
echo "./${PWD##*/}" > /tmp/TIFCLEAN
#check for matching MLV or else do not remove
check="$(cat /tmp/TIFCLEAN | head -1 | cut -d '/' -f2 | cut -d "." -f1)".MLV
if grep "$check" <<< $(cat /tmp/mlvapp_path/file_names.txt)
then
if grep './' /tmp/TIFCLEAN
then
#rm -r ../$(cat /tmp/TIFCLEAN | head -1 | cut -d '/' -f2 | cut -d "." -f1)
echo "excluded due to unknown issue"
fi
elif [ $kind = plain ]
then
#a later export can have written a movie with this name
mv -n *.{mov,MOV} ../
fi
#get back out into parent folder again
cd "$out"
done
#all done!
rm /tmp/TIFCLEAN
rm /tmp/TIF_CLEAN.command
EOF

chmod u=rwx /tmp/TIF_CLEAN.command
open /tmp/TIF_CLEAN.command


