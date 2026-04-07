#pragma once

#include <string>

#include "common/context.h"
#include "system/sm_manager.h"

class AggregateQueryHandler {
   public:
    explicit AggregateQueryHandler(SmManager *sm_manager) : sm_manager_(sm_manager) {}

    bool can_handle(const std::string &sql) const;
    void execute_sql(const std::string &sql, Context *context) const;

   private:
    SmManager *sm_manager_;
};
