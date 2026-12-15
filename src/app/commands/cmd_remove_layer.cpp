// Aseprite  | Copyright (C) 2001-2016 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "app/commands/cmd_remove_layer.h"

#include "app/app.h"
#include "app/commands/command.h"
#include "app/context_access.h"
#include "app/document_api.h"
#include "app/modules/gui.h"
#include "app/ui/status_bar.h"
#include "app/ui/timeline.h"
#include "app/transaction.h"
#include "doc/layer.h"
#include "doc/sprite.h"
#include "ui/alert.h"
#include "ui/widget.h"

namespace app
{

bool wouldRemoveAllLayers(int layersInRange, int totalLayers)
{
  return layersInRange == totalLayers;
}

bool wouldRemoveTheLastLayer(int totalLayers)
{
  return totalLayers == 1;
}

bool anyLayerHidden(const std::vector<bool>& layerVisibility)
{
  for (bool visible : layerVisibility)
  {
    if (!visible)
      return true;
  }
  return false;
}

class RemoveLayerCommand : public Command
{
public:
  RemoveLayerCommand();

protected:
  bool onEnabled(Context* context) override;
  void onExecute(Context* context) override;
};

RemoveLayerCommand::RemoveLayerCommand()
  : Command("RemoveLayer", "Remove Layer", CmdRecordableFlag)
{
}

bool RemoveLayerCommand::onEnabled(Context* context)
{
  return context->checkFlags(ContextFlags::ActiveDocumentIsWritable | ContextFlags::HasActiveSprite |
                             ContextFlags::HasActiveLayer | ContextFlags::ActiveLayerIsEditable);
}

void RemoveLayerCommand::onExecute(Context* context)
{
  std::string layer_name;
  ContextWriter writer(context);
  Document* document(writer.document());
  Sprite* sprite(writer.sprite());
  Layer* layer(writer.layer());
  {
    // TODO the range of selected layer should be in doc::Site.
    auto range = App::instance()->timeline()->range();
    if (range.enabled())
    {
      std::vector<Layer*> toRemove;
      for (LayerIndex idx = range.layerEnd(); idx >= range.layerBegin(); --idx)
      {
        if (Layer* candidate = sprite->indexToLayer(idx))
          toRemove.push_back(candidate);
      }
      // Skip descendants whose ancestor folder is already in toRemove.
      std::vector<Layer*> rootsToRemove;
      for (Layer* candidate : toRemove)
      {
        bool ancestorIncluded = false;
        for (Layer* other : toRemove)
        {
          if (other != candidate && candidate->hasAncestor(other))
          {
            ancestorIncluded = true;
            break;
          }
        }
        if (!ancestorIncluded)
          rootsToRemove.push_back(candidate);
      }

      std::vector<Layer*> allLayers;
      sprite->allLayers(allLayers);
      int removedCount = 0;
      for (Layer* l : allLayers)
      {
        for (Layer* r : rootsToRemove)
        {
          if (l == r || l->hasAncestor(r))
          {
            ++removedCount;
            break;
          }
        }
      }

      if (wouldRemoveAllLayers(removedCount, int(allLayers.size())))
      {
        ui::Alert::show("Error<<You cannot delete all layers.||&OK");
        return;
      }

      std::vector<bool> visibility;
      for (Layer* r : rootsToRemove)
      {
        visibility.push_back(r->isVisibleHierarchy());
      }
      if (anyLayerHidden(visibility) && ui::Alert::show("Warning"
                                                        "<<One or more of the selected layers are hidden."
                                                        "<<Do you really want to delete them?"
                                                        "||&Yes||&No") != 1)
        return;

      Transaction transaction(writer.context(), "Remove Layer");
      DocumentApi api = document->getApi(transaction);
      for (Layer* r : rootsToRemove)
      {
        api.removeLayer(r);
      }
      transaction.commit();
    }
    else
    {
      std::vector<Layer*> allLayers;
      sprite->allLayers(allLayers);
      int removedCount = 0;
      for (Layer* l : allLayers)
      {
        if (l == layer || l->hasAncestor(layer))
          ++removedCount;
      }
      if (wouldRemoveAllLayers(removedCount, int(allLayers.size())))
      {
        ui::Alert::show("Error<<You cannot delete the last layer.||&OK");
        return;
      }

      if (!layer->isVisible() && ui::Alert::show("Warning"
                                                 "<<The layer \"%s\" is hidden."
                                                 "<<Do you really want to delete it?"
                                                 "||&Yes||&No",
                                                 layer->name().c_str()) != 1)
        return;

      layer_name = layer->name();

      Transaction transaction(writer.context(), "Remove Layer");
      DocumentApi api = document->getApi(transaction);
      api.removeLayer(layer);
      transaction.commit();
    }
  }
  update_screen_for_document(document);

  StatusBar::instance()->invalidate();
  if (!layer_name.empty())
    StatusBar::instance()->showTip(1000, "Layer `%s' removed", layer_name.c_str());
  else
    StatusBar::instance()->showTip(1000, "Layers removed");
}

std::unique_ptr<Command> CommandFactory::createRemoveLayerCommand()
{
  return std::make_unique<RemoveLayerCommand>();
}

} // namespace app
