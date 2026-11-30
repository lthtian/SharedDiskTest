#pragma once
#include "exports.hpp"

void serveNbd(Socket socket, Exports& exports, const sockaddr_in& remote);
