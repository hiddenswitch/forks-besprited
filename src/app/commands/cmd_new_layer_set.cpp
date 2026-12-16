// Aseprite  | Copyright (C) 2001-2015 David Capello
// Besprited | Copyright (C) 2026      Veritaware
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "app/app.h"
#include "app/commands/command.h"
#include "app/commands/param_names.h"
#include "app/commands/params.h"
#include "app/context_access.h"
#include "app/document_api.h"
#include "app/find_widget.h"
#include "app/load_widget.h"
#include "app/modules/gui.h"
#include "app/transaction.h"
#include "app/ui/main_window.h"
#include "app/ui/status_bar.h"
#include "app/ui/timeline.h"
#include "doc/layer.h"
#include "doc/sprite.h"
#include "ui/ui.h"

#include <cstdio>
#include <cstring>

namespace app
{

using namespace ui;

namespace
{

int get_max_group_num(const Layer* layer)
{
  int max = 0;
  if (std::strncmp(layer->name().c_str(), "Group ", 6) == 0)
    max = std::strtol(layer->name().c_str() + 6, nullptr, 10);

  if (layer->isFolder())
  {
    const auto* folder = static_cast<const LayerFolder*>(layer);
    for (auto it = folder->getLayerBegin(), end = folder->getLayerEnd(); it != end; ++it)
    {
      int tmp = get_max_group_num(*it);
      max = MAX(tmp, max);
    }
  }
  return max;
}

std::string get_unique_group_name(const Sprite* sprite)
{
  char buf[256];
  std::snprintf(buf, sizeof(buf), "Group %d", get_max_group_num(sprite->folder()) + 1);
  return buf;
}

} // namespace

class NewLayerSetCommand : public Command
{
public:
  explicit NewLayerSetCommand(const char* cmdId = "NewLayerSet", const char* friendly = "New Group")
    : Command(cmdId, friendly, CmdRecordableFlag)
  {
  }

protected:
  void onLoadParams(const Params& params) override;
  std::vector<CommandParamInfo> onDescribeParams() const override;
  bool onEnabled(Context* context) override;
  void onExecute(Context* context) override;

private:
  bool m_ask = false;
  bool m_top = false;
  std::string m_name;
};

void NewLayerSetCommand::onLoadParams(const Params& params)
{
  m_ask = (params.get(param::kAsk) == "true");
  m_top = (params.get(param::kTop) == "true");
  m_name = params.get(param::kName);
}

std::vector<CommandParamInfo> NewLayerSetCommand::onDescribeParams() const
{
  return {
      {param::kAsk, "Ask the user for the group name (true or false).", false, "false"},
      {param::kTop, "Create the group on top; false inserts it above the active layer.", false, "false"},
      {param::kName, "Name of the new group. Empty generates a \"Group N\" name.", false, ""},
  };
}

bool NewLayerSetCommand::onEnabled(Context* context)
{
  return context->checkFlags(ContextFlags::ActiveDocumentIsWritable | ContextFlags::HasActiveSprite);
}

void NewLayerSetCommand::onExecute(Context* context)
{
  ContextWriter writer(context);
  Document* document(writer.document());
  Sprite* sprite(writer.sprite());
  std::string name = !m_name.empty() ? m_name : get_unique_group_name(sprite);

  if (m_ask && App::instance()->isGui())
  {
    std::unique_ptr<Window> window(app::load_widget<Window>("new_layer.xml", "new_layer_set"));
    Widget* nameWidget = app::find_widget<Widget>(window.get(), "name");
    nameWidget->setText(name.c_str());
    nameWidget->setMinSize(gfx::Size(128, 0));

    window->openWindowInForeground();

    if (window->closer() != window->findChild("ok"))
      return;

    name = window->findChild("name")->text();
  }

  Layer* activeLayer = writer.layer();
  Layer* layer = nullptr;
  {
    Transaction transaction(writer.context(), "New Group");
    DocumentApi api = document->getApi(transaction);
    layer = api.newLayerFolder(sprite, name);
    if (activeLayer && !m_top)
      api.restackLayerAfter(layer, activeLayer->parent(), activeLayer);
    transaction.commit();
  }

  update_screen_for_document(document);

  if (StatusBar::instance())
  {
    StatusBar::instance()->invalidate();
    StatusBar::instance()->showTip(1000, "Group `%s' created", name.c_str());
  }
  if (App::instance()->mainWindow())
    App::instance()->mainWindow()->popTimeline();
}

class GroupLayersCommand : public Command
{
public:
  GroupLayersCommand()
    : Command("GroupLayers", "Group Layers", CmdRecordableFlag)
  {
  }

protected:
  void onLoadParams(const Params& params) override { m_name = params.get(param::kName); }

  std::vector<CommandParamInfo> onDescribeParams() const override
  {
    return {{param::kName, "Name of the group. Empty generates a \"Group N\" name.", false, ""}};
  }

  bool onEnabled(Context* context) override
  {
    return context->checkFlags(ContextFlags::ActiveDocumentIsWritable | ContextFlags::HasActiveSprite |
                               ContextFlags::HasActiveLayer);
  }

  void onExecute(Context* context) override
  {
    ContextWriter writer(context);
    Document* document = writer.document();
    Sprite* sprite = writer.sprite();
    std::vector<Layer*> selected;
    if (Timeline* timeline = App::instance()->timeline())
    {
      auto range = timeline->range();
      if (range.enabled())
      {
        for (LayerIndex idx = range.layerBegin(); idx <= range.layerEnd(); ++idx)
        {
          if (Layer* l = sprite->indexToLayer(idx))
            selected.push_back(l);
        }
      }
    }
    if (selected.empty() && writer.layer())
      selected.push_back(writer.layer());

    const std::string name = !m_name.empty() ? m_name : get_unique_group_name(sprite);
    LayerFolder* group = nullptr;
    {
      Transaction transaction(writer.context(), "Group Layers");
      group = document->getApi(transaction).groupLayers(sprite, selected, name);
      transaction.commit();
    }
    if (!group)
      return;

    update_screen_for_document(document);
    if (StatusBar::instance())
    {
      StatusBar::instance()->invalidate();
      StatusBar::instance()->showTip(1000, "Grouped into `%s'", name.c_str());
    }
  }

private:
  std::string m_name;
};

class UngroupLayersCommand : public Command
{
public:
  UngroupLayersCommand()
    : Command("UngroupLayers", "Ungroup Layers", CmdRecordableFlag)
  {
  }

protected:
  bool onEnabled(Context* context) override
  {
    if (!context->checkFlags(ContextFlags::ActiveDocumentIsWritable | ContextFlags::HasActiveLayer))
      return false;
    const ContextReader reader(context);
    const Layer* layer = reader.layer();
    return layer && layer->isFolder() && layer != reader.sprite()->folder();
  }

  void onExecute(Context* context) override
  {
    ContextWriter writer(context);
    Layer* layer = writer.layer();
    if (!layer || !layer->isFolder() || layer == writer.sprite()->folder())
      return;
    Document* document = writer.document();
    const std::string oldName = layer->name();
    {
      Transaction transaction(writer.context(), "Ungroup Layers");
      document->getApi(transaction).ungroup(static_cast<LayerFolder*>(layer));
      transaction.commit();
    }
    update_screen_for_document(document);
    if (StatusBar::instance())
    {
      StatusBar::instance()->invalidate();
      StatusBar::instance()->showTip(1000, "Ungrouped `%s'", oldName.c_str());
    }
  }
};

std::unique_ptr<Command> CommandFactory::createNewLayerSetCommand()
{
  return std::make_unique<NewLayerSetCommand>("NewLayerSet", "New Layer Set");
}

std::unique_ptr<Command> CommandFactory::createNewGroupCommand()
{
  return std::make_unique<NewLayerSetCommand>("NewGroup", "New Group");
}

std::unique_ptr<Command> CommandFactory::createGroupLayersCommand()
{
  return std::make_unique<GroupLayersCommand>();
}

std::unique_ptr<Command> CommandFactory::createUngroupLayersCommand()
{
  return std::make_unique<UngroupLayersCommand>();
}

} // namespace app
