/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <fstream>
#include <string>
#include <string_view>

namespace KODI::LINUX
{
namespace MOUNT
{
inline bool UsesNetworkCache(std::string_view type)
{
  // FUSE can also be local. Exclude fuseblk (e.g. ntfs-3g) and fusectl.
  return type == "nfs" || type == "nfs4" || type == "cifs" || type == "smb3" ||
         type == "fuse" || (type.size() > 5 && type.substr(0, 5) == "fuse.");
}

inline std::string MountId(std::istream& fdinfo)
{
  std::string line;
  while (std::getline(fdinfo, line))
  {
    if (line.compare(0, 7, "mnt_id:") != 0)
      continue;

    const auto start = line.find_first_not_of(" \t", 7);
    if (start != std::string::npos &&
        line.find_first_not_of("0123456789", start) == std::string::npos)
      return line.substr(start);
    break;
  }
  return {};
}

inline bool IsNetworkMount(std::istream& mountinfo, const std::string& id)
{
  if (id.empty())
    return false;

  std::string line;
  while (std::getline(mountinfo, line))
  {
    if (line.find(' ') != id.size() || line.compare(0, id.size(), id) != 0)
      continue;

    // Optional fields vary. The filesystem type immediately follows the separator.
    const auto separator = line.find(" - ");
    if (separator == std::string::npos)
      return false;
    const auto start = separator + 3;
    const auto end = line.find(' ', start);
    return end != std::string::npos &&
           UsesNetworkCache(std::string_view(line).substr(start, end - start));
  }
  return false;
}
} // namespace MOUNT

// Use the open descriptor in Kodi's mount namespace. This follows symlinks and
// bind mounts without resolving the path again or touching the backing storage.
inline bool IsNetworkMount(int fd)
{
  std::ifstream fdinfo("/proc/self/fdinfo/" + std::to_string(fd));
  const auto id = MOUNT::MountId(fdinfo);
  if (id.empty())
    return false;

  std::ifstream mountinfo("/proc/self/mountinfo");
  return MOUNT::IsNetworkMount(mountinfo, id);
}
} // namespace KODI::LINUX
