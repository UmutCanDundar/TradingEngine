// `index` represents the session order as defined in the configuration file.
// The same index is used for all arrays associated with sockets and sess_mngr.

#include "NetworkIO.h"
#include "LoginController.h"
#include "SoupBinTcp.h"
#include "ErrorHandler.h"
#include "Logger.h"

#include <unistd.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <cerrno>
#include <cstring>

NetworkIO::NetworkIO(spscRxPacketQueue_t &receiver_to_parser, spscTxPacketQueue_t &builder_to_sender, SessionManager &sess_mngr, SoupBinTcp &sbt, LoginController &login, TxPacketPoolManager &txPkt_pool, const std::atomic<bool>& running_engine) 
   :  receiver_to_parser_(receiver_to_parser),
      builder_to_sender_(builder_to_sender),
      sess_mngr_(sess_mngr),
      sbt_(sbt),
      login_(login),
      txPkt_pool_(txPkt_pool),
      epoll_fd_(createEpoll()),  
      socks_(Init_Sockets()),
      running_engine_(running_engine)
{
      for (size_t i = 0; i < PACKET_QUEUE_CAPACITY; i++)
         free_pkt_list_.push(&packet_pool_[i]);
}

std::array<int, MAX_SESSIONS> NetworkIO::Init_Sockets() 
{
   std::array<int, MAX_SESSIONS> socks{};
   for (size_t index = 0; index < MAX_SESSIONS; index++)
   {
      auto* cxt = sess_mngr_.getSessionContext(index); 
      if(cxt->socket_index != index)
         break;

      int sock = createSocket(index, cxt->protocol);
      sock = setupSocket(sock, *cxt);
      socks[index] = sock;
   }
  
   return socks;
}

void NetworkIO::makeSocketNonBlocking(int sock) noexcept
{
   int flags;

   while (true)
   {
      flags = fcntl(sock, F_GETFL, 0);
      if (flags != -1)
         break;

      if (errno == EINTR)
         continue;
   }

   while (true)
   {
      if (fcntl(sock, F_SETFL, flags | O_NONBLOCK) != -1)
         break;

      if (errno == EINTR)
         continue;
   }
}

int NetworkIO::createEpoll() noexcept
{
   int epoll_fd;
   while (true)
   {
      epoll_fd = epoll_create1(0);
      if (epoll_fd != -1)
         break;

      if (errno == EINTR)
         continue; 
   }

   return epoll_fd;
}

void NetworkIO::addEpoll(int sock, uint64_t epoll_data, uint32_t events) const 
{
   if (sock < 0)
   {
      LOG_ERROR("addEpoll called with invalid fd: {}", sock);
      return;
   }

   epoll_event ev{};
   ev.events = events;
   ev.data.u64 = epoll_data;

   while (true)
   {
      if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, sock, &ev) != -1)
         break;

      if (errno == EINTR)
         continue;
   }
}

void NetworkIO::modEpoll(int sock, uint64_t epoll_data, uint32_t events) const noexcept
{

   epoll_event ev{};
   ev.events = events;
   ev.data.u64 = epoll_data;

   while (true)
   {
      if (epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, sock, &ev) != -1)
         break;

      if (errno == EINTR)
         continue;
   }
}

int NetworkIO::createSocket(size_t index, Protocol prot) 
{
   int sock_type = (prot == Protocol::ITCH) ? SOCK_DGRAM : SOCK_STREAM;
   int sock = -1;
   
   while (true)
   {
      // socket creation
      sock = ::socket(AF_INET, sock_type, 0);
      if(UNLIKELY(sock < 0)) 
      {
         switch (errno)
         {
            case EINTR:
               continue; 
            case EMFILE:
            case ENFILE:
            case ENOMEM:
            case EAFNOSUPPORT:
            case EPROTONOSUPPORT:
            default:
               LOG_ERROR("socket() failed with errno {} for index {}", errno, index);
               return -1;
         }
      }
      // socket created successfully

      // set socket options
      int reuse = 1;
      if (UNLIKELY(::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0))
      {
         switch (errno)
         {
            case EBADF:    
            case ENOTSOCK:
               LOG_ERROR("setsockopt failed (errno {}) for index {}, retrying with new socket", errno, index);
               ::close(sock);
               continue;
            case EINVAL:
            case ENOPROTOOPT:
            case EACCES:
            case EFAULT:
            default:
               LOG_ERROR("setsockopt(SO_REUSEADDR) failed (errno {}) for index {}", errno, index);
               ::close(sock);
               return -1;
         }
      }
      // socket options set successfully
      break;
   }
   
   return sock;
}

void NetworkIO::closeSocket(uint8_t index) noexcept
{
   int sock = socks_[index];

   if (sock == -1)
      return; 

   epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, sock, nullptr);
   ::close(sock);
   sess_mngr_.ResetState(index);
   
   auto& state = socket_states_[index];
   if(state.spare_exist) 
   {
      auto* spare_rx = state.spare_rx_pkt;
      state = {};
      state.spare_rx_pkt = spare_rx;
      state.spare_exist = true;
   }
   else
   {
      state = {};
   }
      
   pending_write_[index].clear();
   socks_[index] = -1;
}

int NetworkIO::setupSocket(int sock, const SessionContext& cxt) 
{
   uint8_t index = cxt.socket_index;
   uint64_t epoll_data = epollPackData(index, cxt.venue, cxt.protocol);
   socket_states_[index].epoll_data = epoll_data;

   sockaddr_in addr{};
   addr.sin_family = AF_INET;
   addr.sin_port = cxt.port;
   memset(addr.sin_zero, 0, sizeof(addr.sin_zero));

   // socket connection for TCP
   if (cxt.protocol == Protocol::OUCH || cxt.protocol == Protocol::FIX) 
   {
      addr.sin_addr.s_addr = cxt.ip; 

      makeSocketNonBlocking(sock);

      if (UNLIKELY(::connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0))
      {
         switch (errno)
         {
         case EISCONN:
            return sock; 
         case EINPROGRESS:
            addEpoll(sock, epoll_data, EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLET);
            socket_states_[index].connection_pending = true;
            break;
         case ECONNREFUSED:
         case ETIMEDOUT:
         case EADDRINUSE:
            if(ErrorHandler::handleError(errno))
            {
               reconnect(index);
            }
            else
            {
               LOG_ERROR("Process Aborted after {} retries", MAX_RETRY_COUNT);
               closeSocket(index);
               return -1;
            }
            break;
         case ENETUNREACH:
         case EHOSTUNREACH:
         case EINVAL:
         case EAFNOSUPPORT:
         case EACCES:
         case EFAULT:
            ErrorHandler::handleError(errno);
            closeSocket(index);
            return -1;
         default:
            LOG_ERROR("Unknown error on connect: {}", errno);
            closeSocket(index);
            return -1;
         }
      } 
      else 
      {
         addEpoll(sock, epoll_data, EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLET);
         sess_mngr_.setSessionConnected(index, true);
         
         auto *sess_state = sess_mngr_.getSessionState(index);
         auto login_decision = login_.LoginDecider(sess_state);
         if(LIKELY(login_decision == LoginDecision::TryAgain))
         {
            TxPacket *txPkt = txPkt_pool_.get_txPkt();
            login_.LoginAttempt(*txPkt, index, *sess_state);
            send(*txPkt, sock, index, socket_states_[index]);
         }
         else if(login_decision == LoginDecision::AlreadyLoggedIn)
         {
            return sock;
         }
         else
         {
            LOG_ERROR("Process Aborted after {} login attempts", ALLOWED_LOGIN_ATTEMPT);
            closeSocket(index);
            return -1;
         }
      }
   }
      
   // socket binding for UDP
   else 
   {
      addr.sin_addr.s_addr = htonl(INADDR_ANY);
     
      if (UNLIKELY(::bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0))
      {
         switch (errno)
         {
            case EINTR:
            case ENOBUFS:
            case ENOMEM:
               
               if (ErrorHandler::handleError(errno))
               {
                  reconnect(index); 
               }
               else
               {
                  LOG_ERROR("Bind aborted after {} retries", MAX_RETRY_COUNT);
                  closeSocket(index);
                  return -1;
               }
               break;
            case EADDRINUSE:
            case EADDRNOTAVAIL:
            case EACCES:
            case EINVAL:
               ErrorHandler::handleError(errno);
               closeSocket(index);
               return -1;

            default:
               LOG_ERROR("Unknown bind error: {}", errno);
               closeSocket(index);
               return -1;
         }
      }
      else
      {
         makeSocketNonBlocking(sock);

         // //multicast join and record joined IPs
         // joined_ips[index] = 0;
         
         //    ip_mreq mreq{{cxt.ip}, {htonl(INADDR_ANY)}};
            
         //    if (UNLIKELY(::setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0))
         //    {
         //       switch (errno)
         //       {
         //       case EADDRINUSE:
         //          break;

         //       case EADDRNOTAVAIL:
         //          ErrorHandler::handleError(errno);
         //          closeSocket(index);
         //          return -1;

         //       case EINVAL:
         //          ErrorHandler::handleError(errno);
         //          closeSocket(index);
         //          return -1;
         //       default:
         //          LOG_ERROR("Unknown join-multicast error: {}", errno);
         //          closeSocket(index);
         //          return -1;
         //       }
         //    }
         //    sess_mngr_.setSessionMulticast(index, true);
         //    joined_ips[index] = cxt.ip;
         
      
         // if(joined_ips[index] == 0)
         // {
         //    LOG_ERROR("No multicast groups joined for port {}", cxt.port);
         //    closeSocket(index);
         //    return -1;
         // }

         addEpoll(sock, epoll_data, EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLET);
        
      }
   } 
   // socket connected/bound

   return sock;
}

int NetworkIO::reconnect(uint8_t index) 
{
   auto *cxt = sess_mngr_.getSessionContext(index);

   closeSocket(index);
   int sock = createSocket(index, cxt->protocol);
   setupSocket(sock, *cxt);
   return sock;
}

void NetworkIO::recv_send() 
{
   constexpr int MAX_EVENTS = 10;
   epoll_event events[MAX_EVENTS];
   
   while (running_engine_.load(std::memory_order_acquire))
   {
      TxPacket* txPkt;
      while (builder_to_sender_.pop(txPkt))
      {
         trySend(*txPkt);
      }
      
      int nfds = epoll_wait(epoll_fd_, events, MAX_EVENTS, 0);
      if (UNLIKELY(nfds < 0))
      {
         if (LIKELY(errno == EINTR))
            continue;
      }

      for (int i = 0; i < nfds; ++i)
      {
         uint64_t epoll_data = events[i].data.u64;
         size_t index = epollUnpackData<size_t>(epoll_data);
         int sock = socks_[index];
         auto& states = socket_states_[index];

         if(UNLIKELY(sock == -1)) 
            continue;

         //TxPacket sending
         if (events[i].events & EPOLLOUT) // Check if event is writable (EPOLLOUT) ---
         {
            
            if(UNLIKELY(states.connection_pending))
            {
               handleEINPROGRESS(sock,states,index);
               continue;
            }
            else
            {
               send(*states.active_pkt, sock, index, states);

               TxPacket *txPkt;

               while (!states.active_pkt && pending_write_[index].pop(txPkt))
               {
                  send(*txPkt, sock, index, states);      
               }

               if (!states.active_pkt)
               {
                  modEpoll(sock, states.epoll_data, EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLET);
                  states.is_EPOLLOUT_set = false;
               }
            }
         }

         // RxPacket receiving
         if (events[i].events & EPOLLIN)
         {
            auto& pend_read = pending_read_[index];  

            while (true)
            {
               RxPacket *pending_pkt = nullptr;
               while (pend_read.pop(pending_pkt))
               {
                  if(pending_pkt->partial == true) 
                  {
                     pend_read.push(pending_pkt);
                     break;
                  }
                  else
                  {
                     if (!receiver_to_parser_.push(pending_pkt))
                        pend_read.push(pending_pkt);
                  }
               }
              
               RxPacket *rxPkt = nullptr;
               if(states.spare_exist) 
                  rxPkt = states.spare_rx_pkt;
               else if(!free_pkt_list_.pop(rxPkt))
                  break;

               ssize_t len = 0;    
               rxPkt->protocol = epollUnpackData<Protocol>(epoll_data);
               rxPkt->venue = epollUnpackData<Venue>(epoll_data);

               if (!(rxPkt->protocol == Protocol::ITCH))
               {
                  len = ::recv(sock, rxPkt->data.data(), rxPkt->data.size(), 0);
                  rxPkt->len = len;
               }
               else
               {
                  len = ::recvfrom(sock, rxPkt->data.data(), rxPkt->data.size(), 0, nullptr, nullptr);
                  rxPkt->len = len;
               }


               if (len < 0)
               {
                  if (errno == EAGAIN || errno == EWOULDBLOCK)
                  {
                     keepPacketAsSpare(rxPkt, states);
                     break;
                  }
                  else if (errno == EINTR)
                  {
                     keepPacketAsSpare(rxPkt, states);
                     continue;
                  }
                  else
                  {
                     keepPacketAsSpare(rxPkt, states);
                     closeSocket(index);
                     break;
                  }
               }
               else if (len == 0)
               {
                  keepPacketAsSpare(rxPkt, states);
                  closeSocket(index);
                  break;
               }
               else
               {
                  states.spare_rx_pkt = nullptr;
                  states.spare_exist = false;

                  bool try_push = true;
                  if (rxPkt->protocol == Protocol::OUCH)
                     try_push = SBTPacketHandler(rxPkt, len, pend_read, index);

                  if(!try_push) 
                  { 
                     keepPacketAsSpare(rxPkt, states);  
                     
                     if (socks_[index] == -1)
                        break;
                     
                     continue; 
                  }

                  if (!receiver_to_parser_.push(rxPkt))
                  {
                     pend_read.push(rxPkt);
                     
                     if (pend_read.back() && !(pend_read.back())->partial)
                       pend_read.swap_last_two();
                  }
               }
            }
         }
      }
   }
}

void NetworkIO::handleEINPROGRESS(int sock, SocketState& states, uint8_t index) 
{      
      int error = 0;
      socklen_t len = sizeof(error);

      if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &error, &len) < 0)
      {
         LOG_ERROR("getsockopt failed for index {}", index);
         states.connection_pending = false;

         if (ErrorHandler::handleError(errno))
         {
            reconnect(index);
         }
         else
         {
            LOG_ERROR("Process Aborted after {} retries", MAX_RETRY_COUNT);
            closeSocket(index);
         }

         return;
      }

      if (error != 0)
      {
         LOG_ERROR("Connection failed for index {} with error {}", index, error);
         states.connection_pending = false;

         if (ErrorHandler::handleError(error))
         {
            reconnect(index);
         }
         else
         {
            LOG_ERROR("Process Aborted after {} retries", MAX_RETRY_COUNT);
            closeSocket(index);
         }

         return;
      }

      states.connection_pending = false;
      sess_mngr_.setSessionConnected(index, true);
      modEpoll(sock, states.epoll_data, EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLET);
      states.is_EPOLLOUT_set = false;


      auto *sess_state = sess_mngr_.getSessionState(index);
      auto login_decision = login_.LoginDecider(sess_state);
      if (LIKELY(login_decision == LoginDecision::TryAgain))
      {
         TxPacket *txPkt = txPkt_pool_.get_txPkt();
         login_.LoginAttempt(*txPkt, index, *sess_state);
         send(*txPkt, sock, index, socket_states_[index]);
      }
      else if (login_decision == LoginDecision::AlreadyLoggedIn)
      {
         return;
      }
      else
      {
         LOG_ERROR("Process Aborted after {} login attempts", ALLOWED_LOGIN_ATTEMPT);
         closeSocket(index);
         return;
      }
}

bool NetworkIO::SBTPacketHandler(RxPacket *rxPkt, size_t recv_len, CustomQueue<RxPacket *, PENDING_CAPACITY>& pend_read, size_t index) 
{
   uint16_t data_offset = 0;
   auto *next_pkt_start = rxPkt->data.data();
   
   RxPacket *rxPkt_pending;
   while (pend_read.pop(rxPkt_pending))
   {
      if (rxPkt_pending->partial)
      {
         if(!rxPkt_pending->is_len_received)
         {
            rxPkt_pending->len = ((rxPkt_pending->len << 8) | *next_pkt_start) + 2;
            rxPkt_pending->is_len_received = true;
            rxPkt_pending->last_pkt_remaining_len = rxPkt_pending->len - 1;
         }

         uint16_t remaining = std::min(static_cast<uint16_t>(rxPkt_pending->last_pkt_remaining_len), 
                                       rxPkt->len
                              );

         std::memcpy(rxPkt_pending->data.data() + (rxPkt_pending->len - rxPkt_pending->last_pkt_remaining_len), 
                     next_pkt_start, 
                     remaining);

         uint16_t remaining_after_next_pkt = rxPkt_pending->last_pkt_remaining_len - remaining; 
         
         if (remaining_after_next_pkt == 0) 
         {            
            rxPkt_pending->partial = false;
            rxPkt_pending->msg_count = 1;
            rxPkt_pending->offsets[0] = 0;
            data_offset += remaining;
            next_pkt_start += remaining;
         }
         else 
         {
            rxPkt_pending->last_pkt_remaining_len -= remaining;
            pend_read.push(rxPkt_pending);
            goto end_of_loop;
         }
      }

      if (!receiver_to_parser_.push(rxPkt_pending))
         pend_read.push(rxPkt_pending);
      
   }
   end_of_loop:

   if(data_offset >= recv_len) 
      return false;

   while (recv_len > data_offset)
   {
      uint16_t pkt_len;
      bool len_partial = false; 
      
      if (recv_len - data_offset == 1)
      {
         pkt_len = *next_pkt_start;
         len_partial = true;
      }
      else
      {
         pkt_len = Endian::read_u16_be(next_pkt_start) + 2;
      }

      if (pkt_len + data_offset > recv_len || len_partial)
      {
         RxPacket *rxPkt_partial;

         if(!free_pkt_list_.pop(rxPkt_partial)) 
         {
            rxPkt_partial = &partial_packet_pool_[next_partialpkt++ & (PARTIAL_PACKET_POOL_CAPACITY - 1)];
            rxPkt_partial->release_this_pkt = false;
         }

         std::memcpy(rxPkt_partial->data.data(), next_pkt_start, recv_len - data_offset);
         rxPkt_partial->partial = true;
         rxPkt_partial->len = pkt_len;
         rxPkt_partial->last_pkt_remaining_len = pkt_len - (recv_len - data_offset);
         rxPkt_partial->protocol = rxPkt->protocol;
         rxPkt_partial->venue = rxPkt->venue;
         
         if(len_partial)
         {
            rxPkt_partial->is_len_received = false;
            rxPkt_partial->last_pkt_remaining_len = 0;
         }

         pend_read.push(rxPkt_partial);

         return false;
      }

      auto sbt_action = sbt_.pkt_handler(next_pkt_start, index);
      data_offset += pkt_len;
      next_pkt_start += pkt_len;

      switch (sbt_action)
      {
      case SBTAction::ToParser:
         rxPkt->offsets[rxPkt->msg_count++] = data_offset - pkt_len;
         break; 

      case SBTAction::Reconnect:
         reconnect(index);
         return false;

      case SBTAction::Disconnect:
         closeSocket(index);
         return false;

      default:
         return false;
      }  
   }

   return true;
}

void NetworkIO::send(TxPacket& txPkt, int sock, uint8_t index, SocketState &states) 
{
   while (txPkt.offset < txPkt.len)
   {
      ssize_t sent = ::send(sock, txPkt.data.data() + txPkt.offset, txPkt.len - txPkt.offset,0);
      if(sent > 0)
      {
         txPkt.offset += sent;
         continue;
      }
      else if (sent < 0)
      {
         if (errno == EAGAIN || errno == EWOULDBLOCK)
         {
            if (!states.is_EPOLLOUT_set)
            {
               modEpoll(sock, states.epoll_data, EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLET);
               states.is_EPOLLOUT_set = true;
            }

            states.active_pkt = &txPkt;
            return;
         }
         else
         {
            if (errno == EINTR)
               continue;

            closeSocket(index);
            LOG_ERROR("Fatal error ({}) occurred on send", errno);
            return;
         }
      }
   }
   pipeline_seq.fetch_add(1, std::memory_order_release); // Tx pipeline test end
   states.active_pkt = nullptr;
}

NetworkIO::~NetworkIO() 
{
   for (uint8_t index = 0; index < MAX_SESSIONS; index++)
   {
      if (joined_ips[index] != 0)
      {
            ip_mreq mreq{{joined_ips[index]}, {htonl(INADDR_ANY)}};
            ::setsockopt(socks_[index], IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
      }
      closeSocket(index);
   }
}