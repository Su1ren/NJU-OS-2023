.PHONY: clean

mkfs: mkfs.c ../include/ufs.h ../framework/user.h
	gcc -O1 -Wall -Werror -o $@ -I../framework $< -I../include

clean:
	rm -rf mkfs
