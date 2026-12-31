#!/bin/sh
# Run this script with locale as the current directory
set -o errexit
echo ";; Recreating oldassity.pot using .h, .cpp and .mm files"
for path in ../modules/mod-* ../libraries/lib-* ../include ../src ../crashreporter ; do
   find "$path" -name \*.h -o -name \*.cpp -o -name \*.mm
done | LC_ALL=C sort | \
sed -E 's#^\.\./##' |\
xgettext --files-from=- --from-code=UTF-8 \
--no-wrap \
--default-domain=oldassity \
--directory=.. \
--keyword=_ --keyword=XO --keyword=XC:1,2c --keyword=XXO --keyword=XXC:1,2c --keyword=XP:1,2 --keyword=XPC:1,2,4c \
--add-comments=" i18n" \
--add-location=file  \
--copyright-holder='Audacity Team' \
--package-name="oldassity" \
--package-version='3.4.2' \
--msgid-bugs-address="https://github.com/sean-v8/oldassity/issues" \
--add-location=file -L C++ -o oldassity.pot
echo ";; Adding nyquist files to oldassity.pot"
for path in ../plug-ins ; do find "$path" -name \*.ny -not -name rms.ny; done | LC_ALL=C sort | \
sed -E 's#^\.\./##' |\
xgettext --files-from=- --from-code=UTF-8 \
--no-wrap \
--default-domain=oldassity \
--directory=.. \
--keyword=_ --keyword=_C:1,2c --keyword=ngettext:1,2 --keyword=ngettextc:1,2,4c \
--add-comments=" i18n" \
--add-location=file  \
--copyright-holder='Audacity Team' \
--package-name="oldassity" \
--package-version='3.4.2' \
--msgid-bugs-address="https://github.com/sean-v8/oldassity/issues" \
--add-location=file -L Lisp -j -o oldassity.pot
echo ";; Adding resource files to oldassity.pot"
for path in ../resources ; do 
   find "$path" -name \*.xml
done | \
sed -E 's#^\.\./##' |\
xgettext --files-from=- --from-code=UTF-8 \
--its=resources.its \
--no-wrap \
--default-domain=oldassity \
--directory=.. \
--add-location=file  \
--copyright-holder='Audacity Team' \
--package-name="oldassity" \
--package-version='3.4.2' \
--msgid-bugs-address="https://github.com/sean-v8/oldassity/issues" \
-j -o oldassity.pot

if test "${OLDASSITY_ONLY_POT:-${AUDACITY_ONLY_POT:-}}" = 'y'; then
    exit 0
fi
echo ";; Updating the .po files - Updating Project-Id-Version"
for i in *.po; do
    sed -e '/^"Project-Id-Version:/c\
    "Project-Id-Version: oldassity 3.4.2\\n"' $i > TEMP; mv TEMP $i
done
echo ";; Updating the .po files"
sed 's/.*/echo "msgmerge --lang=& &.po oldassity.pot -o &.po";\
msgmerge --no-wrap --lang=& &.po oldassity.pot -o &.po;/g' LINGUAS | bash
echo ";; Removing '#~|' (which confuse Windows version of msgcat)"
for i in *.po; do
    sed '/^#~|/d' $i > TEMP; mv TEMP $i
done
echo ""
echo ";;Translation updated"
echo ""
head -n 11 oldassity.pot | tail -n 3
wc -l oldassity.pot
