#pragma D option quiet
#pragma D option bufsize=8m
#pragma D option switchrate=20hz

int last;

fbt::mtp_mt_frame:entry
/arg3 >= 38 && *(uint8_t *)arg2 == 0x75 && (*(uint8_t *)(arg2 + 22) > 0 || last > 0)/
{
	this->p = (uint8_t *)arg2;
	this->n = this->p[22];
	last = this->n;
	printf("F %d n=%d b=%d", timestamp / 1000000, this->n, this->p[23] & 1);
}

fbt::mtp_mt_frame:entry
/arg3 >= 38 + 30 && *(uint8_t *)arg2 == 0x75 && *(uint8_t *)(arg2 + 22) >= 1/
{
	this->r = (uint8_t *)(arg2 + 38);
	printf(" [%d st=%x x=%d y=%d]", this->r[0], this->r[1],
	    *(int16_t *)(this->r + 4), *(int16_t *)(this->r + 6));
}

fbt::mtp_mt_frame:entry
/arg3 >= 38 + 60 && *(uint8_t *)arg2 == 0x75 && *(uint8_t *)(arg2 + 22) >= 2/
{
	this->r = (uint8_t *)(arg2 + 68);
	printf(" [%d st=%x x=%d y=%d]", this->r[0], this->r[1],
	    *(int16_t *)(this->r + 4), *(int16_t *)(this->r + 6));
}

fbt::mtp_mt_frame:entry
/arg3 >= 38 && *(uint8_t *)arg2 == 0x75 && (*(uint8_t *)(arg2 + 22) > 0 || last == 0)/
{
	printf("\n");
}

fbt::mtp_mt_frame:entry
/arg3 >= 38 && *(uint8_t *)arg2 == 0x75 && (*(uint8_t *)(arg2 + 23) & 1)/
{
	printf("END %d\n", timestamp / 1000000);
	exit(0);
}
