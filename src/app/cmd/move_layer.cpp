// Aseprite  | Copyright (C) 2001-2015 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "app/cmd/move_layer.h"

#include "doc/document.h"
#include "doc/document_event.h"
#include "doc/layer.h"
#include "doc/sprite.h"

namespace app::cmd
{

using namespace doc;

MoveLayer::MoveLayer(const Layer* layer, const Layer* afterThis)
  : MoveLayer(layer, afterThis ? afterThis->parent() : layer->parent(), afterThis)
{
}

MoveLayer::MoveLayer(const Layer* layer, const LayerFolder* newParent, const Layer* afterThis)
  : m_layer(layer)
  , m_oldParent(layer->parent())
  , m_oldAfterThis(layer->getPrevious())
  , m_newParent(newParent ? newParent : layer->parent())
  , m_newAfterThis(afterThis)
{
}

void MoveLayer::move(LayerFolder* targetParent, Layer* afterThis)
{
  Layer* layer = m_layer.layer();
  if (!layer || !targetParent)
    return;

  // Invariants: Background layer stays in root, and a folder cannot move into itself or its own descendant.
  if (layer->isBackground() && targetParent != layer->sprite()->folder())
    targetParent = layer->sprite()->folder();
  if (layer == targetParent || targetParent->hasAncestor(layer))
    return;
  if (afterThis && afterThis->parent() != targetParent)
    afterThis = nullptr;
  if (afterThis == layer)
    afterThis = layer->getPrevious();

  LayerFolder* curParent = layer->parent();
  if (curParent == targetParent)
  {
    curParent->stackLayer(layer, afterThis);
    curParent->incrementVersion();
  }
  else
  {
    if (curParent)
    {
      curParent->removeLayer(layer);
      curParent->incrementVersion();
    }
    targetParent->addLayer(layer);
    targetParent->stackLayer(layer, afterThis);
    targetParent->incrementVersion();
  }
}

void MoveLayer::onExecute()
{
  move(static_cast<LayerFolder*>(m_newParent.layer()), m_newAfterThis.layer());
}

void MoveLayer::onUndo()
{
  move(static_cast<LayerFolder*>(m_oldParent.layer()), m_oldAfterThis.layer());
}

void MoveLayer::onFireNotifications()
{
  Layer* layer = m_layer.layer();
  Document* doc = layer->sprite()->document();
  DocumentEvent ev(doc);
  ev.sprite(layer->sprite());
  ev.layer(layer);
  doc->notifyObservers<DocumentEvent&>(&DocumentObserver::onLayerRestacked, ev);
}

} // namespace app::cmd
