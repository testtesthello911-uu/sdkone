/**
 * @file ss_vidcodec.c  SoftStudio: video codec registry (see
 * ss_vidcodec.h).  A plain libre list: codecs are appended by
 * vidcodec_register() and searched by name; the first entry with
 * an encoder (or decoder) wins, so a hardware codec prepended by
 * ss_hw_video.c takes precedence over the software one with the
 * same name.
 *
 * Built only when SOFTSTUDIO_VIDEO is defined (the registry is
 * part of the video layer); otherwise this file is empty.
 */

#include <string.h>
#include <re.h>
#include <rem.h>
#include "ss_vidcodec.h"

#ifdef SOFTSTUDIO_VIDEO


void vidcodec_register(struct list *vidcodecl, struct vidcodec *vc)
{
	if (!vidcodecl || !vc)
		return;

	list_append(vidcodecl, &vc->le, vc);
}


/* Prepend a codec to the registry (used by ss_hw_video.c so a
 * hardware codec wins over the software one with the same name —
 * the find functions return the FIRST entry with an encoder). */
void vidcodec_register_first(struct list *vidcodecl, struct vidcodec *vc)
{
	if (!vidcodecl || !vc)
		return;

	list_prepend(vidcodecl, &vc->le, vc);
}


struct vidcodec *vidcodec_find(const struct list *vidcodecl,
			       const char *name, const char *variant)
{
	struct le *le;

	if (!vidcodecl || !name)
		return NULL;

	for (le = list_head(vidcodecl); le; le = le->next) {
		struct vidcodec *vc = le->data;

		if (str_casecmp(vc->name, name) != 0)
			continue;
		if (variant && vc->variant &&
		    str_casecmp(vc->variant, variant) != 0)
			continue;

		return vc;
	}

	return NULL;
}


struct vidcodec *vidcodec_find_encoder(const struct list *vidcodecl,
				       const char *name)
{
	struct le *le;

	if (!vidcodecl || !name)
		return NULL;

	for (le = list_head(vidcodecl); le; le = le->next) {
		struct vidcodec *vc = le->data;

		if (str_casecmp(vc->name, name) == 0 &&
		    vc->encupdh && vc->ench)
			return vc;
	}

	return NULL;
}


struct vidcodec *vidcodec_find_decoder(const struct list *vidcodecl,
				       const char *name)
{
	struct le *le;

	if (!vidcodecl || !name)
		return NULL;

	for (le = list_head(vidcodecl); le; le = le->next) {
		struct vidcodec *vc = le->data;

		if (str_casecmp(vc->name, name) == 0 &&
		    vc->decupdh && vc->dech)
			return vc;
	}

	return NULL;
}


#else /* !SOFTSTUDIO_VIDEO */

typedef int ss_vidcodec_disabled;

#endif /* SOFTSTUDIO_VIDEO */
