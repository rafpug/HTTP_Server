#include "smartalloc.h"
#include <stdio.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <stdlib.h>
#include <signal.h>
#include <poll.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>

#define POLL_TIMEOUT -1
#define READ_BUF_SIZE 64000

#define HTTP1_1_HEADER "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n"

#define HTTP1_0_HEADER "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n"
#define IMPLEMENTED "[\r\n{ \"feature\": \"about\", \"URL\": \"/json/about.json\"},{ \"feature\": \"quit\", \"URL\": \"/json/quit\"}]\r\n"

#define ABOUT "{\n  \"author\": \"John Bellardo\",  \"email\": \"bellardo@calpoly.edu\",  \"major\": \"CSC\"}\n"

#define QUIT "{\n  \"result\": \"success\"\n}\n"
int server = -1;

int pending_exit = 0;

struct client {
   char *read_buf;
   size_t read_buf_size;
   size_t read_bytes;
   char *write_buf;
   size_t write_buf_size;
   size_t written_bytes;
   int state;
   int fd;
   int reading_headers;
   int quit;
   struct client *next;
   struct client *prev;
};

struct client *head = NULL;
int client_cnt = 0;
struct pollfd *fds = NULL;

void cleanup() {
   close(server);

   struct client *cur = head;
   while (cur != NULL) {
      if (cur->read_buf) {
         free(cur->read_buf);
      }
      if (cur->write_buf) {
         free(cur->write_buf);
      }
      close(cur->fd);
      void *prev = cur;
      cur = cur->next;
      free(prev);
   }

   if (fds != NULL) {
      free(fds);
   }
   
   printf("Server exiting cleanly.\n");
   fflush(stdout);
   exit(0);
}

void handle_interrupt() {
   pending_exit = 1;
}

void set_nonblocking(int fd) {
   int flags = fcntl(fd, F_GETFL);
   fcntl(fd, F_SETFL, flags | O_NONBLOCK);
   return;
}

void close_client(struct client *curr) {
   close(curr->fd);

   if (curr->read_buf) {
      free(curr->read_buf);
   }

   if (curr->write_buf) {
      free(curr->write_buf);
   }
   
   if (curr == head) {
      head = curr->next;
   }

   if (curr->prev) {
      curr->prev->next = curr->next;
   }
   if (curr->next) {
      curr->next->prev = curr->prev;
   }

   free(curr);
   client_cnt--;
   return;
}

void write_client(struct client *curr) {
   if (curr->written_bytes == curr->write_buf_size) {
      if (curr->quit) {
         /* Quit cmd wants to close server */
         cleanup();
         return;
      }
      /* Close client */
      close_client(curr);
      return;
   }

   ssize_t bytes_written = send(curr->fd, curr->write_buf+curr->written_bytes, curr->write_buf_size-curr->written_bytes, 0);

   if (bytes_written == -1) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
         perror("Failed to write bytes");
         close_client(curr);
      }
      return;
   } else {
      curr->written_bytes += bytes_written;
   }
   return;
}

void fill_response(struct client *curr, const char *header ,const char *resp) {
   
   curr->write_buf_size = strlen(header) + strlen(resp);
   curr->write_buf = malloc(curr->write_buf_size);
   if (curr->write_buf == NULL) { 
      return;
   }
   curr->state++;

   memcpy(curr->write_buf, header, strlen(header));
   memcpy(curr->write_buf+strlen(header), resp, strlen(resp));
   write_client(curr);
}

void parse_client(struct client *curr) {

   curr->read_buf[curr->read_bytes] = '\0';
   char *method = strtok(curr->read_buf, " ");

   if (method == NULL) {
      close_client(curr);
      return;
   }

   if (strcmp(method, "GET")) {
      /* Unknown method */
      close_client(curr);
      return;
   }

   char *url = strtok(NULL, " ");
   if (url == NULL) {
      close_client(curr);
      return;
   }

   char *http = strtok(NULL, "\r\n");   

   const char *http_header = NULL;
   if (http == NULL) {
      http_header = HTTP1_0_HEADER;
   } else if (strcmp(http, "HTTP/1.0") == 0) {
      http_header = HTTP1_0_HEADER;
   } else if (strcmp(http, "HTTP/1.1") == 0) {
      http_header = HTTP1_1_HEADER;
   } else {
      /* Unknown protocol */
      close_client(curr);
      return;
   }

   if (!strcmp(url, "/json/about.json")) {
      fill_response(curr, http_header, ABOUT);   
   } else if (!strcmp(url, "/json/quit")) {
      curr->quit = 1;
      fill_response(curr, http_header, QUIT);
   } else if (!strcmp(url, "/json/implemented.json")) {
      fill_response(curr, http_header, IMPLEMENTED);
   } else {
      close_client(curr);
      /* Unimplemented url */
   }
   return;
}
   



void read_client(struct client *curr) {
   if (curr->read_buf_size == curr->read_bytes) {
      char *realloced = realloc(curr->read_buf, curr->read_buf_size*2+1);
      if (realloced == NULL) {
         return;
      } else {
         curr->read_buf = realloced;
         curr->read_buf_size = curr->read_buf_size*2;
         curr->read_buf[curr->read_buf_size] = '\0';
      }
   }

   ssize_t bytes_read = recv(curr->fd, curr->read_buf+curr->read_bytes, curr->read_buf_size-curr->read_bytes, 0);

   if (bytes_read == -1) {
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
         perror("Failed to read bytes");
         close_client(curr);
      }
      return;
   } else if (bytes_read == 0) {
      /* Client closed */
      close_client(curr);
      return;
   } else {
      curr->read_bytes += bytes_read;
      
      curr->read_buf[curr->read_bytes] = '\0';
      char *terminated = strstr(curr->read_buf, "\r\n\r\n");

      if (terminated != NULL) {
         parse_client(curr);
      }

      /*
      if (curr->read_bytes >= 10) {
         size_t offset = curr->read_bytes-4;
         if (strncmp(curr->read_buf+offset, "\r\n\r\n", 4) == 0) {
            parse_client(curr);
            return;
         }

         if (strncmp(curr->read_buf+offset+2, "\r\n", 2) == 0) {
            char *first_line = strtok(curr->read_buf, "\r\n");
            char *http = strstr(first_line, "HTTP/1.1");
            if (http == NULL) {
               parse_client(curr);
               return;
            }
         } 
      }*/
      
   }

   return;
}   

void accept_client() {
   struct client *new = calloc(1, sizeof(struct client));
   if (new == NULL) {
      return;
   }
   
   new->state = 1;
   new->read_buf = calloc(READ_BUF_SIZE+1, 1);
   if (new->read_buf == NULL) {
      free(new);
      return;
   }
   new->read_buf[READ_BUF_SIZE] = '\0';
   
   new->read_buf_size = READ_BUF_SIZE; 

   new->fd = accept(server, NULL, NULL);
   if (new->fd == -1) {
      perror("Failed to accept new connection");
      free(new->read_buf);
      free(new);
      return;
   }

   set_nonblocking(new->fd);
   client_cnt++;

   if (head == NULL) {
      head = new;
      return;
   }

   struct client *tail = head;
   while(tail->next != NULL) {
      tail = tail->next;
   }

   tail->next = new;
   new->prev = tail;
   return;
}
         
void event_loop() {
   if (fds != NULL) {
      free(fds);
   }
   fds = calloc(sizeof(struct pollfd), client_cnt+1);
   if (fds == NULL) {
      perror("failed allocing fds");
      return;
   }

   fds[0].fd = server;
   fds[0].events = POLLIN;
   
   struct client *cur = head;
   for (int i = 1; i < client_cnt+1; i++) {
      if (cur == NULL) {
         break;
      }
      fds[i].fd = cur->fd;
      
      if(cur->state == 1) {
         /* Reading state */
         fds[i].events = POLLIN;
      } else {
         /* Writing state */
         fds[i].events = POLLOUT;
      }

      cur = cur->next;
   }

   int cur_client_cnt = client_cnt;

   int res = poll(fds, client_cnt+1, POLL_TIMEOUT);
   if (res <= 0) {
         return;
   }

   if (fds[0].revents & POLLIN) {
      accept_client();
   }

   cur = head;
   for (int i = 1; i < cur_client_cnt+1; i++) {
      if (cur == NULL) {
         break;
      }
      
      struct client *next = cur->next;
      if (cur->state == 1) {
         if (fds[i].revents & POLLIN) {
            /* Read is ready */
            read_client(cur);
         }
      } else {
         if (fds[i].revents & POLLOUT) {
            /* Write is ready */
            write_client(cur);
         }
      }
      cur = next;
   }
   
   free(fds);
   fds = NULL;
   return;
}

int main(int argc, char *argv[]){

   struct sigaction sa = {0};
   sa.sa_handler = handle_interrupt;
   sigaction(SIGINT, &sa, NULL);

   struct sigaction sa_sigpipe;
   sa_sigpipe.sa_handler = SIG_IGN;
   sigemptyset(&sa_sigpipe.sa_mask);
   sa_sigpipe.sa_flags = 0;
   sigaction(SIGPIPE, &sa_sigpipe, NULL);

   server = socket(AF_INET6, SOCK_STREAM, 0);
   if (server < 0) {
      perror("Error in creating socket");
      return 1;
   }   

   int off = 0;
   int ret = setsockopt(server, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
   if (ret < 0) {
      perror("Error in setsockopt");
      close(server);
      return 1;
   }

   struct sockaddr_in6 addr = {0};
   addr.sin6_family = AF_INET6;
   if (argc == 2) {
      struct in6_addr inputted_addrv4;
      struct in6_addr inputted_addrv6;
      char ipv4_converted[256];
      
      ret = inet_pton(AF_INET6,argv[1],&inputted_addrv6);
      int ret2 = snprintf(ipv4_converted, sizeof(ipv4_converted), "::ffff:%s", argv[1]);
      int ret3;
      
      if (ret2 >= sizeof(ipv4_converted)) {
         ret3 = 0;
      } else {
         ret3 = inet_pton(AF_INET6,ipv4_converted,&inputted_addrv4);
      }

      if (ret == 1) {
         addr.sin6_addr = inputted_addrv6;
      } else if (ret3 == 1) {
         addr.sin6_addr = inputted_addrv4;
      } else {
         addr.sin6_addr = in6addr_any;
      }      
   } else {
      addr.sin6_addr = in6addr_any;
   }
   
   int binded = bind(server, (struct sockaddr *)&addr, sizeof(addr));
   if ( binded < 0) {
      perror("Error in binding");
      close(server);
      return 1;
   }

   struct sockaddr_in6 binded_addr = {0};
   socklen_t len = sizeof(binded_addr);
   ret = getsockname(server, (struct sockaddr *) &binded_addr, &len);
   if ( ret == -1) {
      perror("getsockname failed");
      close(server);
      return 1;
   }

   printf("HTTP server is using TCP port %u\nHTTPS server is using TCP port -1\n", ntohs(binded_addr.sin6_port)); 
  
   fflush(stdout);
 
   ret = listen(server, SOMAXCONN);
   if (ret < 0) {
      perror("listen failed");
      close(server);
      return 1;
   }
   
   set_nonblocking(server); 

   printf("HTTP server is using TCP port %u\nHTTPS server is using TCP port -1\n", ntohs(binded_addr.sin6_port));
   fflush(stdout);

   while (1){
      if (pending_exit) {
         break;
      }
      event_loop();
   }
   
   cleanup();   
   return 0;
}
