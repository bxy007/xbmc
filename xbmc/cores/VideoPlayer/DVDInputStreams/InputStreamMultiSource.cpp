/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "InputStreamMultiSource.h"

#include "DVDFactoryInputStream.h"
#ifdef HAVE_LIBBLURAY
#include "DVDInputStreamBluray.h"
#endif
#include "DVDInputStreamNavigator.h"
#include "utils/log.h"

#include <algorithm>
#include <utility>

using namespace XFILE;

CInputStreamMultiSource::CInputStreamMultiSource(IVideoPlayer* pPlayer, const CFileItem& fileitem, const std::vector<std::string>& filenames) : InputStreamMultiStreams(DVDSTREAM_TYPE_MULTIFILES, fileitem),
  m_pPlayer(pPlayer),
  m_filenames(filenames)
{
}

CInputStreamMultiSource::~CInputStreamMultiSource()
{
  Close();
}

void CInputStreamMultiSource::Abort()
{
  CDVDInputStream::Abort();

  std::vector<InputStreamPtr> inputs;
  InputStreamPtr opening;
  {
    std::lock_guard lock(m_streamsMutex);
    inputs = m_InputStreams;
    opening = m_openingInput;
  }
  if (opening)
    opening->Abort();
  for (const auto& input : inputs)
    input->Abort();
}

void CInputStreamMultiSource::Close()
{
  {
    std::vector<InputStreamPtr> inputs;
    InputStreamPtr opening;
    {
      std::lock_guard lock(m_streamsMutex);
      inputs.swap(m_InputStreams);
      opening = std::move(m_openingInput);
    }
  }
  m_resumeOptionsSet = false;
  m_hasResumeStartPosition = false;
  m_resumeState.clear();
  CDVDInputStream::Close();
}

void CInputStreamMultiSource::SetResumeOptions(bool hasStartPosition, std::string state)
{
  m_resumeOptionsSet = true;
  m_hasResumeStartPosition = hasStartPosition;
  m_resumeState = std::move(state);
}

std::vector<InputStreamPtr> CInputStreamMultiSource::GetInputStreams() const
{
  std::lock_guard lock(m_streamsMutex);
  return m_InputStreams;
}

InputStreamPtr CInputStreamMultiSource::GetPrimaryInput() const
{
  std::lock_guard lock(m_streamsMutex);
  return m_InputStreams.empty() ? nullptr : m_InputStreams.front();
}

CDVDInputStream::IDisplayTime* CInputStreamMultiSource::GetIDisplayTime()
{
  const auto input = GetPrimaryInput();
  return input ? input->GetIDisplayTime() : nullptr;
}

CDVDInputStream::IPosTime* CInputStreamMultiSource::GetIPosTime()
{
  const auto input = GetPrimaryInput();
  return input ? input->GetIPosTime() : nullptr;
}

bool CInputStreamMultiSource::GetPrimaryState(std::string& xmlstate)
{
  const auto menus = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(GetPrimaryInput());
  return menus && menus->GetState(xmlstate);
}

BitstreamStats CInputStreamMultiSource::GetBitstreamStats() const
{
  return m_stats;
}

int CInputStreamMultiSource::GetBlockSize()
{
  return 0;
}

bool CInputStreamMultiSource::GetCacheStatus(XFILE::SCacheStatus *status)
{
  return false;
}

int64_t CInputStreamMultiSource::GetLength()
{
  int64_t length = 0;
  for (const auto& input : GetInputStreams())
  {
    length = std::max(length, input->GetLength());
  }

  return length;
}

bool CInputStreamMultiSource::IsEOF()
{
  const auto inputs = GetInputStreams();
  return std::all_of(inputs.begin(), inputs.end(), [](const auto& input) { return input->IsEOF(); });
}

CDVDInputStream::ENextStream CInputStreamMultiSource::NextStream()
{
  const auto inputs = GetInputStreams();
  if (Aborted() ||
      std::all_of(inputs.begin(), inputs.end(), [](const auto& input) { return input->IsEOF(); }))
    return NEXTSTREAM_NONE;

  for (const auto& input : inputs)
  {
    const auto next = input->NextStream();
    if (Aborted())
      return NEXTSTREAM_NONE;
    if (next != NEXTSTREAM_NONE)
      return next;
  }

  return NEXTSTREAM_RETRY;
}

bool CInputStreamMultiSource::Open()
{
  if (Aborted() || !m_pPlayer || m_filenames.empty())
    return false;

  for (unsigned int i = 0; i < m_filenames.size(); i++)
  {
    if (Aborted())
      return false;

    const bool isPrimary = i == 0;
    CFileItem fileitem = isPrimary ? m_item : CFileItem(m_filenames[i], false);
    if (!isPrimary)
      fileitem.SetMimeTypeForInternetFile();
    InputStreamPtr inputstream(CDVDFactoryInputStream::CreateInputStream(m_pPlayer, fileitem));
    if (Aborted())
      return false;

    if (!inputstream)
    {
      CLog::Log(LOGERROR,
                "CDVDPlayer::OpenInputStream - unable to create input stream for file [{}]",
                m_filenames[i]);
      if (isPrimary)
        return false;
      continue;
    }

#ifdef HAVE_LIBBLURAY
    if (isPrimary && m_resumeOptionsSet && inputstream->IsStreamType(DVDSTREAM_TYPE_BLURAY))
    {
      static_cast<CDVDInputStreamBluray*>(inputstream.get())
          ->SetResumeOptions(m_hasResumeStartPosition, m_resumeState);
    }
#endif

    {
      std::lock_guard lock(m_streamsMutex);
      if (Aborted())
        return false;
      m_openingInput = inputstream;
    }

    const bool opened = inputstream->Open();
    {
      std::lock_guard lock(m_streamsMutex);
      m_openingInput.reset();
      if (Aborted())
        return false;
    }

    if (!opened)
    {
      CLog::Log(LOGERROR, "CDVDPlayer::OpenInputStream - error opening file [{}]", m_filenames[i]);
      if (isPrimary)
        return false;
      continue;
    }

    if (isPrimary && m_resumeOptionsSet && inputstream->IsStreamType(DVDSTREAM_TYPE_DVD))
    {
      auto* nav = static_cast<CDVDInputStreamNavigator*>(inputstream.get());
      const bool restored = !m_resumeState.empty() && nav->SetState(m_resumeState);
      if (!restored && m_hasResumeStartPosition)
        nav->SelectMainTitle();
    }

    std::lock_guard lock(m_streamsMutex);
    if (Aborted())
      return false;
    m_InputStreams.push_back(std::move(inputstream));
  }

  std::lock_guard lock(m_streamsMutex);
  return !Aborted() && !m_InputStreams.empty();
}

int CInputStreamMultiSource::Read(uint8_t* buf, int buf_size)
{
  return -1;
}

int64_t CInputStreamMultiSource::Seek(int64_t offset, int whence)
{
  return -1;
}

void CInputStreamMultiSource::SetReadRate(uint32_t rate)
{
  for (const auto& input : GetInputStreams())
    input->SetReadRate(rate);
}
