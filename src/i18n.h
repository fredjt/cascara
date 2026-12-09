#ifndef CASCARA_I18N_H
#define CASCARA_I18N_H

/* i18n groundwork (RELEASE_GOALS 0.2.0 §7): every user-visible string goes
 * through _() — or N_() where the string only *marks* a literal for
 * extraction (static tables, where a runtime dgettext() call could not be
 * an initializer) — so `cmake --build <dir> --target pot` can regenerate
 * po/cascara.pot from po/POTFILES.in.
 *
 * This release ships no translation catalogs and does not define
 * ENABLE_NLS, so _() is the identity: English output is byte-identical and
 * no gettext call runs at all (the DoD's "no runtime cost when
 * untranslated").
 *
 * A translation build defines ENABLE_NLS (CMake option CASCARA_ENABLE_NLS,
 * which also wires CASCARA_LOCALEDIR); main() then calls setlocale +
 * bindtextdomain for the "cascara" domain before the app starts. dgettext
 * comes from libc on glibc systems; add libintl to the link line on the
 * rare non-glibc target. With no installed catalog, dgettext returns the
 * msgid — English again, even with ENABLE_NLS on.
 *
 * Strings that must NOT be translated: MPRIS protocol values
 * ("Playing"/"Paused"/"Stopped", "None"/"Track"/"Playlist" — main.c),
 * icon names, CSS classes, keyfile keys, playlist names and other user
 * data, and numeric formats like "%u of %u"-adjacent timestamps.
 */

#include <glib.h>

#ifdef ENABLE_NLS
#include <libintl.h>
#include <locale.h> /* main()'s setlocale(LC_MESSAGES, "") */
#define _(String) dgettext ("cascara", String)
#else
#define _(String) (String)
#endif

/* Marks a literal for xgettext without translating at this point: used in
 * static initializers (the shortcut table's descriptions, sort-column
 * names); the matching _() happens where the string is displayed. */
#define N_(String) (String)

#endif /* CASCARA_I18N_H */
