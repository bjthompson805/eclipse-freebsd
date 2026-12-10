#pragma D option quiet
#pragma D option bufsize=8m
#pragma D option switchrate=20hz

/* first record only: one-finger clicks; end on three records touching */
fbt::mtp_mt_frame:entry
/arg3 >= 38 + 30 && *(uint8_t *)arg2 == 0x75 && *(uint8_t *)(arg2 + 22) >= 1/
{
	this->r = (uint8_t *)(arg2 + 38);
	printf("%d n=%d b=%d st=%d x=%d y=%d p=%d tmaj=%d\n", timestamp / 1000000,
	    *(uint8_t *)(arg2 + 22), *(uint8_t *)(arg2 + 23) & 1, this->r[1],
	    *(int16_t *)(this->r + 4), *(int16_t *)(this->r + 6),
	    *(uint16_t *)(this->r + 26), *(uint16_t *)(this->r + 18));
}

fbt::mtp_mt_frame:entry
/arg3 >= 38 + 90 && *(uint8_t *)arg2 == 0x75 &&
 *(uint8_t *)(arg2 + 39) >= 3 && *(uint8_t *)(arg2 + 39) <= 5 &&
 *(uint8_t *)(arg2 + 69) >= 3 && *(uint8_t *)(arg2 + 69) <= 5 &&
 *(uint8_t *)(arg2 + 99) >= 3 && *(uint8_t *)(arg2 + 99) <= 5/
{
	exit(0);
}
