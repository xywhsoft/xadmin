#ifndef XADMIN_CONTENT_REVIEW_H
#define XADMIN_CONTENT_REVIEW_H

/* Empty uses the historical approval-count policy. Both hosts parse the
 * identical representation before permitting the ordered policy. */
static int XAdmin_ReviewStages(const char* text, int64 ids[10])
{
	int count = 0;
	if (!text || !*text) return 0;
	for (;;) {
		while (*text == ' ') text++;
		if (count == 10 || *text < '1' || *text > '9') return -1;
		int64 id = 0;
		while (*text >= '0' && *text <= '9') {
			int digit = *text++ - '0';
			if (id > (9223372036854775807LL - digit) / 10) return -1;
			id = id * 10 + digit;
		}
		for (int i = 0; i < count; i++) if (ids[i] == id) return -1;
		ids[count++] = id;
		while (*text == ' ') text++;
		if (!*text) return count;
		if (*text++ != ',') return -1;
	}
}
#endif
