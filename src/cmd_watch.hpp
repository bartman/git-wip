#pragma once

#include "command.hpp"

class WatchCmd : public Command {
public:
    std::string name() const override {
        return "watch";
    }

    std::string desc() const override {
        return "watch files and save WIP commits automatically";
    }

    int run(int argc, char *argv[]) override;
};