/* Format checks shared by the Game Boy core and its frontend. */
#ifndef GAMBATTE_CHEAT_CODE_H
#define GAMBATTE_CHEAT_CODE_H

#include <stdbool.h>
#include <stddef.h>

static inline int gambatte_cheat_hex(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	return -1;
}

static inline bool gambatte_cheat_group_valid(const char *code, size_t len, bool *genie)
{
	*genie = len == 7 || len == 11;
	if (!*genie && len != 8)
		return false;
	for (size_t i = 0; i < len; ++i) {
		if (*genie && (i == 3 || i == 7)) {
			if (code[i] != '-') return false;
		} else if (gambatte_cheat_hex(code[i]) < 0) {
			return false;
		}
	}
	/* The encoded high address nibble is complemented. */
	if (*genie)
		return gambatte_cheat_hex(code[6]) >= 8;
	return code[0] == '0' && code[1] == '1';
}

static inline bool gambatte_cheat_code_valid(const char *code)
{
	if (!code)
		return false;
	bool first_genie = false;
	for (size_t group = 0; ; ++group) {
		size_t len = 0;
		while (code[len] && code[len] != '+' && code[len] != ';')
			++len;
		bool genie;
		if (!gambatte_cheat_group_valid(code, len, &genie) ||
		    (group && genie != first_genie))
			return false;
		first_genie = genie;
		if (!code[len])
			return true;
		code += len + 1;
	}
}

#endif
