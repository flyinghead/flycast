#include "common.h"
#include "stdclass.h"
#include "oslib/storage.h"
#include "oslib/i18n.h"
#include <sstream>

[[noreturn]] static void invalidGdiError() {
	throw FlycastException(i18n::T("Invalid GDI file"));
}

static Disc* load_gdi(const char* file, std::vector<u8> *digest)
{
	hostfs::File *t = hostfs::storage().openFile(file, "rb");
	if (t == nullptr)
	{
		ERROR_LOG(GDROM, "Cannot open file '%s' errno %d", file, errno);
		throw FlycastException(strprintf(i18n::T("Cannot open GDI file %s"), file));
	}

	hostfs::FileInfo fileInfo = hostfs::storage().getFileInfo(file);
	size_t gdi_len = fileInfo.size;

	char gdi_data[16384] {};

	if (gdi_len >= sizeof(gdi_data))
	{
		delete t;
		ERROR_LOG(GDROM, "GDI file too big");
		invalidGdiError();
	}

	if (t->read(gdi_data, 1, gdi_len) != gdi_len)
		WARN_LOG(GDROM, "Failed or truncated read of gdi file '%s'", file);
	delete t;

	std::istringstream gdi(gdi_data);
	gdi.imbue(std::locale::classic());

	u32 trackCount = 0;
	gdi >> trackCount;
	if (trackCount < 3 || trackCount > 99) {
		ERROR_LOG(GDROM, "Invalid track count: %d", trackCount);
		invalidGdiError();
	}

	INFO_LOG(GDROM, "GDI: %d tracks", trackCount);

	std::string basepath = hostfs::storage().getParentPath(file);

	MD5Sum md5;

	std::unique_ptr<Disc> disc = std::make_unique<Disc>();
	for (u32 i = 0; i < trackCount; i++)
	{
		std::string track_filename;

		u32 TRACK = 0, FADS = 0, CTRL = 0, SSIZE = 0;
		s32 OFFSET = 0;
		//TRACK FADS CTRL SSIZE file OFFSET
		gdi >> TRACK;
		gdi >> FADS;
		gdi >> CTRL;
		gdi >> SSIZE;

		char last;
		do {
			if (!(gdi >> last))
				invalidGdiError();
		} while (isspace((unsigned char)last));
		
		if (last == '"')
		{
			gdi >> std::noskipws;
			for(;;) {
				if (!(gdi >> last))
					invalidGdiError();
				if (last == '"')
					break;
				track_filename += last;
			}
			gdi >> std::skipws;
		}
		else
		{
			gdi >> track_filename;
			track_filename = last + track_filename;
		}
		gdi >> OFFSET;

		if (TRACK < 1 || TRACK > trackCount) {
			ERROR_LOG(GDROM, "Track number out of bounds: %d", TRACK);
			invalidGdiError();
		}
		if (CTRL != 0 && CTRL != 4) {
			ERROR_LOG(GDROM, "Unsupported track type: %d", CTRL);
			invalidGdiError();
		}
		switch (TRACK)
		{
		case 1:
			if (CTRL != 4) {
				ERROR_LOG(GDROM, "Track 1 must be a data track");
				invalidGdiError();
			}
			break;
		case 2:
			if (CTRL != 0) {
				ERROR_LOG(GDROM, "Track 2 must be an audio track");
				invalidGdiError();
			}
			break;
		case 3:
			if (CTRL != 4) {
				ERROR_LOG(GDROM, "Track 3 must be a data track");
				invalidGdiError();
			}
			if (FADS != 45000) {
				ERROR_LOG(GDROM, "Track 3 should start at 45000, not %d", FADS);
				invalidGdiError();
			}
			break;
		default:
			break;
		}
		if (SSIZE != 2352 && SSIZE != 2048) {
			ERROR_LOG(GDROM, "Unsupported sector size: %d", SSIZE);
			invalidGdiError();
		}

		DEBUG_LOG(GDROM, "file[%d] \"%s\": FAD:%d, CTRL:%d, SSIZE:%d, OFFSET:%d", TRACK, track_filename.c_str(), FADS, CTRL, SSIZE, OFFSET);

		Track t;
		t.StartFAD = FADS + 150;
		t.CTRL = CTRL;

		std::string path = hostfs::storage().getSubPath(basepath, track_filename);
		hostfs::File *file = hostfs::storage().openFile(path, "rb");
		if (file == nullptr)
			throw FlycastException(strprintf(i18n::T("GDI file: Cannot open track %s"), path.c_str()));
		if (digest != nullptr)
			md5.add(file);
		t.file = new RawTrackFile(file, OFFSET, t.StartFAD, SSIZE);
		hostfs::FileInfo fileInfo = hostfs::storage().getFileInfo(path);
		if ((fileInfo.size - OFFSET) % SSIZE != 0)
			WARN_LOG(GDROM, "Warning: Size of track %s is not multiple of sector size %d", track_filename.c_str(), SSIZE);
		t.EndFAD = t.StartFAD + (u32)(fileInfo.size - OFFSET) / SSIZE - 1;
		disc->tracks.push_back(t);
	}

	if (disc->tracks.size() != trackCount) {
		ERROR_LOG(GDROM, "Track count %d but found %d tracks", trackCount, (int)disc->tracks.size());
		invalidGdiError();
	}
	disc->FillGDSession();
	if (digest != nullptr)
		*digest = md5.getDigest();

	return disc.release();
}


Disc* gdi_parse(const char* file, std::vector<u8> *digest)
{
	if (get_file_extension(file) != "gdi")
		return nullptr;

	return load_gdi(file, digest);
}
