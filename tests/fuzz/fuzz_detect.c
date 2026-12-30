/* libFuzzer target: state detection on screen text a session's program
** controls. The input is a fetched screen as the master returns it: plain
** text for --status/--ls-json (tail_fold, det_blocker, composer_find), with
** SGR for the Claude composer gate (faint_text, gate_screen), and the
** auto-allow parse (dch_allow_prompt), and a remote screen's text for the
** X-ray view (xv_plain, #188) as its decoder (ap_cp) reads it, and what a
** failed chord view's any key reads (xv_paste_in, #230). Built with
** -Dmain=dch_main so dch.c's statics are reachable. */
#include "../../dch.c"
#include <stdint.h>

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

int
LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	const char *raw = (const char *)d;
	char *fold, *ident, *title, *end, *z;

	if (n > DET_CAP)
		return 0;
	/* --status: the folded tail, as detect_state reads it */
	if ((fold = tail_fold(raw, n)))
	{
		(void)det_match(det_suppress, sizeof det_suppress /
		                sizeof det_suppress[0], fold);
		(void)det_blocker(fold);
		(void)det_match(det_working, sizeof det_working /
		                sizeof det_working[0], fold);
		(void)det_spinner(fold);
		free(fold);
	}
#ifdef HAVE_LIBGHOSTTY_VT
	{
		/* the composer gate (full build only): SGR-carrying screen to
		** text + faint flags, as screen_faint does */
		size_t k = faint_text(raw, n, NULL, NULL);
		char *txt = calloc(k + 1, 1), *dim = calloc(k + 1, 1), *comp, *sq;

		if (txt && dim && faint_text(raw, n, txt, dim) == k)
		{
			(void)gate_screen(txt, dim, 0);
			(void)gate_screen(txt, dim, 1);
			/* --say's delivery check squeezes the composer row */
			if ((comp = composer_find(txt, &end)) &&
			    (sq = squeeze(composer_text(comp),
			                  (size_t)(end - composer_text(comp)),
			                  (size_t)-1, 0)))
			{
				/* the screen as our own text too: its marks */
				if ((z = squeeze(txt, k, 32, 1)))
					(void)typed_same(z, sq);
				free(z);
				free(sq);
			}
		}
		free(txt);
		free(dim);
	}
#endif
	/* auto-allow parses the plain screen, NUL-terminated as fetched */
	if ((z = malloc(n + 1)))
	{
		memcpy(z, raw, n);
		z[n] = '\0';
		(void)composer_find(z, &end);
		(void)dch_interrupt_screen(z, (long)time(NULL));
		if (dch_allow_prompt(z, &ident, &title))
		{
			free(ident);
			free(title);
		}
		free(z);
	}
	/* the X-ray view's remote On screen (#188): a host's --read --ansi
	** bytes to plain text, on dch-lite too; within its cap, NUL-ended */
	if ((z = xv_plain(raw, n)))
	{
		const char *s;
		unsigned cp;
		int l;

		if (strlen(z) > 8 * DET_CAP)
			abort();
		/* pk_txtto's decoder on it: a sequence of 2+ bytes is valid
		** UTF-8, a broken one a byte alone, drawn as '?' (LOW-R1) */
		for (s = z; *s; s += l)
		{
			(void)ap_cp(s, &l);
			if (l < 1 ||
			    (l > 1 && utf8_at((const unsigned char *)s, &cp) != l))
				abort();
		}
		free(z);
	}
	/* the failed chord view's any key (#230): in a bracketed paste or
	** not, whatever the bytes */
	if (xv_paste_in(d, n, 0) & ~1 || xv_paste_in(d, n, 1) & ~1)
		abort();
	return 0;
}
