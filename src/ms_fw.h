/* ms_fw.h — RetailOS 1.1.2 (39A10023) specifics: the FireWire GUID that signs
   the library, and reloading the Music library in place after a sync. */
#ifndef MS_FW_H
#define MS_FW_H
#include <stdbool.h>
#include <stdint.h>

/* GUID candidates, most likely first (RAM copies, SysInfo, SysInfoExtended,
   /Music/MISC/guid.txt). The engine keeps the one that verifies the current
   signatures. */
int ms_fw_guid_candidates(uint8_t out[][8], int max);

/* Has Music loaded the library since boot? If not, it reads the new files
   when it does, and no restart is needed. */
bool ms_fw_music_loaded(void);

/* Make Music read the new databases without a restart. UI task only.
   Experimental: on the device it has hung or rebooted the iPod every time.
   0 = done, 1 = nothing to do (Music has no library loaded),
   -1 = unknown firmware (a restart is needed). */
int ms_fw_library_reload(void);

#endif
