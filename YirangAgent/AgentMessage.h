#pragma once

#include "CommandNames.h"

#include <expected>
#include <string>

namespace YirangAgent
{
	struct AgentMessage
	{
		std::string command;
		std::string payload;

		std::string target_group;

		std::string reply_queue_url;
	};

	namespace Commands = Contract::Commands;

	auto parse_agent_message(const std::string& text) -> std::expected<AgentMessage, std::string>;
	auto serialize_agent_message(const AgentMessage& message) -> std::string;
}
