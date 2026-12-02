/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GUIImage.h"

#include "GUIMessage.h"
#include "ServiceBroker.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "utils/URIUtils.h"
#include "utils/log.h"

#include <cassert>
#include <utility>

using namespace KODI::GUILIB;

namespace
{
constexpr std::chrono::milliseconds RAPID_CHANGE_WINDOW_MS{120};
constexpr std::chrono::milliseconds RAPID_CHANGE_DEBOUNCE_MS{120};
} // namespace

CGUIImage::CGUIImage(int parentID,
                     int controlID,
                     float posX,
                     float posY,
                     float width,
                     float height,
                     const CTextureInfo& texture)
  : CGUIControl(parentID, controlID, posX, posY, width, height),
    m_texture(CGUITexture::CreateTexture(posX, posY, width, height, texture)),
    m_currentTexture(texture.filename),
    m_allowDebounce(texture.useLarge)
{
  m_crossFadeTime = 0;
  m_currentFadeTime = 0;
  m_lastRenderTime = 0;
  ControlType = GUICONTROL_IMAGE;
  m_bDynamicResourceAlloc=false;
}

CGUIImage::CGUIImage(const CGUIImage& left)
  : CGUIControl(left),
    m_image(left.m_image),
    m_info(left.m_info),
    m_texture(left.m_texture->Clone()),
    m_lastDiffuseColor(left.m_lastDiffuseColor),
    m_currentTexture(left.m_currentTexture),
    m_currentFallback(left.m_currentFallback),
    m_allowDebounce(left.m_allowDebounce)
{
  m_crossFadeTime = left.m_crossFadeTime;
  // defaults
  m_currentFadeTime = 0;
  m_lastRenderTime = 0;
  ControlType = GUICONTROL_IMAGE;
  m_bDynamicResourceAlloc=false;
}

CGUIImage::~CGUIImage(void) = default;

void CGUIImage::UpdateVisibility(const CGUIListItem *item)
{
  CGUIControl::UpdateVisibility(item);

  // now that we've checked for conditional info, we can
  // check for allocation
  AllocateOnDemand();
}

void CGUIImage::UpdateDiffuseColor(const CGUIListItem* item)
{
  if (m_texture->SetDiffuseColor(m_diffuseColor, item))
  {
    MarkDirtyRegion();
  }
}

void CGUIImage::UpdateInfo(const CGUIListItem *item)
{
  // The texture may also depend on info conditions. Update the diffuse color in that case.
  if (m_texture->GetDiffuseColor().HasInfo())
    UpdateDiffuseColor(item);

  if (m_info.IsConstant())
    return; // nothing to do

  // don't allow image to change while animating out
  if (IsHiding())
    return;

  std::string providerFallback;
  const std::string& newFile = item ? m_info.GetItemLabel(item, true, &providerFallback)
                                    : m_info.GetLabel(m_parentID, true, &providerFallback);
  const std::string& skinFallback = m_info.GetFallback();
  const bool isCurrentTarget = newFile == m_currentTexture;
  const bool isPendingTarget = m_pendingCommitTime && newFile == m_pendingTexture;
  const bool targetChanged = m_pendingCommitTime ? !isPendingTarget : !isCurrentTarget;
  bool rapidChange = false;
  if (targetChanged)
  {
    const auto now = std::chrono::steady_clock::now();
    rapidChange = m_lastObservedChangeTime && now - *m_lastObservedChangeTime < RAPID_CHANGE_WINDOW_MS;
    m_lastObservedChangeTime = now;
  }

  if (isCurrentTarget)
  {
    ClearPendingTexture();
    UpdateCurrentFallback(std::move(providerFallback), skinFallback);
    return;
  }

  if (!item && m_allowDebounce && m_crossFadeTime > 1 && IsVisible() && IsVisibleFromSkin() &&
      m_texture->IsAllocated() &&
      (isPendingTarget || (rapidChange && !m_currentTexture.empty() && !newFile.empty() &&
                           !URIUtils::HasExtension(newFile, ".gif"))) &&
      !CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_guiSmartRedraw)
  {
    if (!isPendingTarget)
    {
      m_pendingTexture = newFile;
      m_pendingCommitTime = *m_lastObservedChangeTime + RAPID_CHANGE_DEBOUNCE_MS;
    }
    if (m_pendingFallback.provider != providerFallback)
      m_pendingFallback.provider = std::move(providerFallback);
    if (m_pendingFallback.skin != skinFallback)
      m_pendingFallback.skin = skinFallback;
    return;
  }

  ClearPendingTexture();
  m_currentFallback = {std::move(providerFallback), skinFallback};
  SetTextureFileName(newFile, true);
}

bool CGUIImage::IsHiding()
{
  return HasProcessed() && IsAnimating(ANIM_TYPE_HIDDEN) && !IsVisibleFromSkin();
}

void CGUIImage::ClearPendingTexture()
{
  if (!m_pendingCommitTime)
    return;

  m_pendingCommitTime.reset();
  m_pendingTexture.clear();
  m_pendingFallback = {};
}

void CGUIImage::UpdateCurrentFallback(std::string&& providerFallback, const std::string& skinFallback)
{
  const bool providerChanged = m_currentFallback.provider != providerFallback;
  const bool skinChanged = m_currentFallback.skin != skinFallback;
  if (!providerChanged && !skinChanged)
    return;

  const std::string& activeFile = m_texture->GetFileName();
  if (activeFile != m_currentTexture)
  {
    // Keep the provider fallback if it is still current, even if the skin fallback changed.
    const bool useProvider = !providerFallback.empty() && providerFallback != m_currentTexture &&
                             (providerChanged || activeFile == m_currentFallback.provider);
    if (m_texture->SetFileName(useProvider ? providerFallback : skinFallback))
      MarkDirtyRegion();
  }

  if (providerChanged)
    m_currentFallback.provider = std::move(providerFallback);
  if (skinChanged)
    m_currentFallback.skin = skinFallback;
}

void CGUIImage::AllocateOnDemand()
{
  // if we're hidden, we can free our resources and return
  if (!IsVisible() && m_visible != DELAYED)
  {
    if (m_bDynamicResourceAlloc && m_texture->IsAllocated())
      FreeResourcesButNotAnims();
    return;
  }

  // either visible or delayed - we need the resources allocated in either case
  if (!m_texture->IsAllocated())
    AllocResources();
}

void CGUIImage::Process(unsigned int currentTime, CDirtyRegionList &dirtyregions)
{
  if (m_pendingCommitTime && !IsHiding() && IsVisible() && m_texture->IsAllocated() &&
      std::chrono::steady_clock::now() >= *m_pendingCommitTime)
  {
    m_currentFallback = std::move(m_pendingFallback);
    SetTextureFileName(m_pendingTexture, true);
    ClearPendingTexture();
  }

  // check whether our image failed to allocate, and if so drop back to the fallback image
  if (m_texture->FailedToAlloc() && m_texture->GetFileName() != m_currentFallback.skin)
  {
    const bool useProvider = !m_currentFallback.provider.empty() &&
                             m_texture->GetFileName() != m_currentFallback.provider;
    if (m_texture->SetFileName(useProvider ? m_currentFallback.provider : m_currentFallback.skin))
      MarkDirtyRegion();
  }

  if (m_crossFadeTime)
  {
    bool changed = false;

    // make sure our texture has started allocating
    changed |= m_texture->AllocResources();

    // compute the frame time
    unsigned int frameTime = 0;
    if (m_lastRenderTime)
      frameTime = currentTime - m_lastRenderTime;
    if (!frameTime)
      frameTime = (unsigned int)(1000 / CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS());
    m_lastRenderTime = currentTime;

    if (m_fadingTextures.size())  // have some fading images
    { // anything other than the last old texture needs to be faded out as per usual
      for (auto i = m_fadingTextures.begin(); i != m_fadingTextures.end() - 1;)
      {
        if (!ProcessFading(i->get(), frameTime, currentTime, changed))
          i = m_fadingTextures.erase(i);
        else
          ++i;
      }

      if (m_texture->ReadyToRender() || m_texture->GetFileName().empty())
      { // fade out the last one as well
        if (!ProcessFading(m_fadingTextures.back().get(), frameTime, currentTime, changed))
          m_fadingTextures.pop_back();
      }
      else
      { // keep the last one fading in
        CFadingTexture* texture = m_fadingTextures.back().get();
        texture->m_fadeTime += frameTime;
        if (texture->m_fadeTime > m_crossFadeTime)
          texture->m_fadeTime = m_crossFadeTime;

        changed |= texture->m_texture->SetAlpha(GetFadeLevel(texture->m_fadeTime));
        changed |= texture->m_texture->SetDiffuseColor(m_diffuseColor);
        changed |= texture->m_texture->Process(currentTime);
      }
    }

    if (m_texture->ReadyToRender() || m_texture->GetFileName().empty())
    { // fade the new one in
      m_currentFadeTime += frameTime;
      if (m_currentFadeTime > m_crossFadeTime || frameTime == 0) // for if we allocate straight away on creation
        m_currentFadeTime = m_crossFadeTime;
    }
    changed |= m_texture->SetAlpha(GetFadeLevel(m_currentFadeTime));

    if (changed)
      MarkDirtyRegion();
  }

  if (!m_texture->GetDiffuseColor().HasInfo())
  {
    // Only update diffuse color if it has changed
    UTILS::COLOR::Color currentColor = m_diffuseColor;
    if (currentColor != m_lastDiffuseColor)
    {
      m_lastDiffuseColor = currentColor;
      UpdateDiffuseColor(nullptr);
    }
  }

  if (m_texture->Process(currentTime))
    MarkDirtyRegion();

  CGUIControl::Process(currentTime, dirtyregions);
}

void CGUIImage::Render()
{
  if (!IsVisible()) return;

  for (auto& itr : m_fadingTextures)
    itr->m_texture->Render();

  m_texture->Render();

  CGUIControl::Render();
}

bool CGUIImage::ProcessFading(CGUIImage::CFadingTexture *texture, unsigned int frameTime, unsigned int currentTime, bool &changed)
{
  assert(texture);
  if (texture->m_fadeTime <= frameTime)
  { // time to kill off the texture
    changed = true;
    return false;
  }
  // render this texture
  texture->m_fadeTime -= frameTime;

  changed |= texture->m_texture->SetAlpha(GetFadeLevel(texture->m_fadeTime));
  changed |= texture->m_texture->SetDiffuseColor(m_diffuseColor);
  changed |= texture->m_texture->Process(currentTime);

  return true;
}

bool CGUIImage::OnAction(const CAction&)
{
  return false;
}

bool CGUIImage::OnMessage(CGUIMessage& message)
{
  if (message.GetMessage() == GUI_MSG_REFRESH_THUMBS)
  {
    if (!m_info.IsConstant())
      FreeTextures(true); // true as we want to free the texture immediately
    return true;
  }
  else if (message.GetMessage() == GUI_MSG_SET_FILENAME)
  {
    SetFileName(message.GetLabel());
    return true;
  }
  else if (message.GetMessage() == GUI_MSG_GET_FILENAME)
  {
    message.SetLabel(GetFileName());
    return true;
  }
  return CGUIControl::OnMessage(message);
}

void CGUIImage::AllocResources()
{
  if (m_texture->GetFileName().empty())
    return;

  CGUIControl::AllocResources();
  m_texture->AllocResources();
}

void CGUIImage::FreeTextures(bool immediately /* = false */)
{
  ClearPendingTexture();
  m_lastObservedChangeTime.reset();
  m_texture->FreeResources(immediately);
  for (const auto& texture : m_fadingTextures)
    texture->FreeResources(immediately);
  m_fadingTextures.clear();
  if (!m_info.IsConstant()) // constant textures never change
  {
    m_currentTexture.clear();
    m_currentFallback = {};
    m_texture->SetFileName("");
  }
}

void CGUIImage::FreeResources(bool immediately)
{
  FreeTextures(immediately);
  CGUIControl::FreeResources(immediately);
}

void CGUIImage::SetInvalid()
{
  m_texture->SetInvalid();
  CGUIControl::SetInvalid();
}

// WORKAROUND - we are currently resetting all animations when this is called, which shouldn't be the case
//              see CGUIControl::FreeResources() - this needs remedying.
void CGUIImage::FreeResourcesButNotAnims()
{
  FreeTextures();
  m_bAllocated=false;
  m_hasProcessed = false;
}

void CGUIImage::DynamicResourceAlloc(bool bOnOff)
{
  m_bDynamicResourceAlloc = bOnOff;
  m_texture->DynamicResourceAlloc(bOnOff);
  CGUIControl::DynamicResourceAlloc(bOnOff);
}

bool CGUIImage::CanFocus() const
{
  return false;
}

float CGUIImage::GetTextureWidth() const
{
  return m_texture->GetTextureWidth();
}

float CGUIImage::GetTextureHeight() const
{
  return m_texture->GetTextureHeight();
}

CRect CGUIImage::CalcRenderRegion() const
{
  CRect region = m_texture->GetRenderRect();

  for (const auto& itr : m_fadingTextures)
    region.Union(itr->m_texture->GetRenderRect());

  return CGUIControl::CalcRenderRegion().Intersect(region);
}

const std::string &CGUIImage::GetFileName() const
{
  return m_texture->GetFileName();
}

void CGUIImage::SetAspectRatio(const CAspectRatio &aspect)
{
  m_texture->SetAspectRatio(aspect);
}

void CGUIImage::SetCrossFade(unsigned int time)
{
  m_crossFadeTime = time;
  if (!m_crossFadeTime && m_texture->IsLazyLoaded() && !m_info.GetFallback().empty())
    m_crossFadeTime = 1;
}

void CGUIImage::SetFileName(const std::string& strFileName, bool setConstant, const bool useCache)
{
  if (strFileName != (m_pendingCommitTime ? m_pendingTexture : m_currentTexture))
    m_lastObservedChangeTime = std::chrono::steady_clock::now();
  ClearPendingTexture();

  if (setConstant)
  {
    m_info.SetLabel(strFileName, "", GetParentID());
    m_currentFallback = {};
  }
  else if (m_currentTexture != strFileName)
  {
    m_currentFallback = {{}, m_info.GetFallback()};
  }

  SetTextureFileName(strFileName, useCache);
}

void CGUIImage::SetTextureFileName(const std::string& filename, bool useCache)
{
  // Set whether or not to use cache
  m_texture->SetUseCache(useCache);

  if (m_currentTexture == filename)
    return;

  if (m_crossFadeTime)
  {
    if (m_texture->ReadyToRender() || m_texture->GetFileName().empty())
    { // save the current image
      m_fadingTextures.push_back(std::make_unique<CFadingTexture>(m_texture.get(), m_currentFadeTime));
      MarkDirtyRegion();
    }
    m_currentFadeTime = 0;
  }
  m_currentTexture = filename;
  if (m_texture->SetFileName(m_currentTexture))
    MarkDirtyRegion();
}

#ifdef _DEBUG
void CGUIImage::DumpTextureUse()
{
  if (m_texture->IsAllocated())
  {
    if (GetID())
      CLog::Log(LOGDEBUG, "Image control {} using texture {}", GetID(), m_texture->GetFileName());
    else
      CLog::Log(LOGDEBUG, "Using texture {}", m_texture->GetFileName());
  }
}
#endif

void CGUIImage::SetWidth(float width)
{
  m_texture->SetWidth(width);
  CGUIControl::SetWidth(m_texture->GetWidth());
}

void CGUIImage::SetHeight(float height)
{
  m_texture->SetHeight(height);
  CGUIControl::SetHeight(m_texture->GetHeight());
}

void CGUIImage::SetPosition(float posX, float posY)
{
  m_texture->SetPosition(posX, posY);
  CGUIControl::SetPosition(posX, posY);
}

void CGUIImage::SetInfo(const GUIINFO::CGUIInfoLabel &info)
{
  ClearPendingTexture();
  m_info = info;
  // a constant image never needs updating
  if (m_info.IsConstant())
  {
    m_currentTexture = m_info.GetLabel(0);
    m_currentFallback = {{}, m_info.GetFallback()};
    m_texture->SetFileName(m_currentTexture);
  }
}

unsigned char CGUIImage::GetFadeLevel(unsigned int time) const
{
  float amount = (float)time / m_crossFadeTime;
  // we want a semi-transparent image, so we need to use a more complicated
  // fade technique.  Assuming a black background (not generally true, but still...)
  // we have
  // b(t) = [a - b(1-t)*a] / a*(1-b(1-t)*a),
  // where a = alpha, and b(t):[0,1] -> [0,1] is the blend function.
  // solving, we get
  // b(t) = [1 - (1-a)^t] / a
  const float alpha = 0.7f;
  return (unsigned char)(255.0f * (1 - pow(1-alpha, amount))/alpha);
}

std::string CGUIImage::GetDescription(void) const
{
  return GetFileName();
}

