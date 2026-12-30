/*
 * Terminal Capture Game - portable Windows/Linux server and client.
 *
 * Build Linux:
 *   gcc -std=c11 -O2 -Wall -Wextra terminal_game.c -o terminal_game
 * Build Windows (MinGW):
 *   gcc -std=c11 -O2 -Wall terminal_game.c -o terminal_game.exe -lws2_32
 *
 * Run server (host is Player A): ./terminal_game server [port]
 * Run client: ./terminal_game client <server-ip> [port]
 *
 * Controls (no Enter): W/A/S/D move, Q snatch, R attack, ESC quit.
 * The server is authoritative. No graphics library or browser is used.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#ifdef _WIN32
  #ifndef _WIN32_WINNT
  #define _WIN32_WINNT 0x0600
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <conio.h>
  #define strtok_r strtok_s
  typedef SOCKET socket_t;
  #define CLOSESOCK closesocket
  #define SOCKERR() WSAGetLastError()
  #define WOULD_BLOCK(e) ((e)==WSAEWOULDBLOCK)
#else
  #include <unistd.h>
  #include <signal.h>
  #include <fcntl.h>
  #include <termios.h>
  #include <sys/types.h>
  #include <sys/socket.h>
  #include <sys/select.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <netinet/tcp.h>
  typedef int socket_t;
  #define INVALID_SOCKET (-1)
  #define SOCKET_ERROR (-1)
  #define CLOSESOCK close
  #define SOCKERR() errno
  #define WOULD_BLOCK(e) ((e)==EAGAIN || (e)==EWOULDBLOCK)
#endif

#define N 25
#define R 12
#define MAX_CLIENTS 4
#define PORT_DEFAULT 8080
#define BUF_SIZE 8192

typedef struct {
    int on, r, c, sr, sc, box, carry, score;
    int dr, dc;
    time_t stun;
} Player;

static Player p[4];
static char board[N][N];
static int got[4][4], drop[N][N][4];
static int totalPlayers, joined, roundOver, gameOver, roundNo;
static time_t deadline;
static char message[200] = "Waiting for players...";
static socket_t peers[4] = { INVALID_SOCKET, INVALID_SOCKET, INVALID_SOCKET, INVALID_SOCKET };
static int peerSlot[4] = {-1,-1,-1,-1};

#ifdef _WIN32
static int net_init(void) {
    WSADATA w;
    return WSAStartup(MAKEWORD(2,2), &w) == 0;
}
static void net_cleanup(void) { WSACleanup(); }
static void set_nonblocking(socket_t s) {
    u_long mode = 1;
    ioctlsocket(s, FIONBIO, &mode);
}
#else
static int net_init(void) { signal(SIGPIPE, SIG_IGN); return 1; }
static void net_cleanup(void) {}
static void set_nonblocking(socket_t s) {
    int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);
}
#endif

static int send_all(socket_t s, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, buf + sent, (int)(len - sent), 0);
        if (n <= 0) return 0;
        sent += (size_t)n;
    }
    return 1;
}

static int player_at(int r, int c) {
    for (int i=0;i<4;i++) if (p[i].on && p[i].r==r && p[i].c==c) return i;
    return -1;
}

static void start_round(void) {
    static const double dir[3][4][2] = {
        {{0,-1},{0,1}},
        {{-.5,.866},{1,0},{-.5,-.866}},
        {{-.707,.707},{.707,.707},{.707,-.707},{-.707,-.707}}
    };
    static const double wall[3] = {5,6,6.5};
    int ids[4], n=0;
    for (int i=0;i<4;i++) if (p[i].on) ids[n++]=i;
    if (n < 2) return;
    double h=wall[n-2];
    memset(drop,0,sizeof drop);
    memset(got,0,sizeof got);
    for (int r=0;r<N;r++) for (int c=0;c<N;c++) {
        int y=r-R, x=c-R, inside=0;
        board[r][c] = y*y+x*x > R*R+R ? '_' : '.';
        if (board[r][c]=='_') continue;
        for (int s=0;s<n;s++) {
            double out=y*dir[n-2][s][0]+x*dir[n-2][s][1];
            double side=x*dir[n-2][s][0]-y*dir[n-2][s][1];
            if (out < h-.7) continue;
            int gate=out<=h+.7 && side>=-1.2 && side<=1.2;
            board[r][c]=(inside++ || (out<=h+.7 && !gate)) ? '#' : (char)('0'+ids[s]);
        }
    }
    board[R][R]=board[R-3][R-3]=board[R-3][R+3]=board[R+3][R-3]=board[R+3][R+3]='#';
    for (int s=0;s<n;s++) {
        int i=ids[s];
        double dy=dir[n-2][s][0], dx=dir[n-2][s][1], mid=(h+R)/2;
        p[i].on=1; p[i].box=8; p[i].carry=-1; p[i].score=0; p[i].stun=0;
        p[i].r=(int)(R+dy*(R-1)+.5); p[i].c=(int)(R+dx*(R-1)+.5);
        p[i].sr=(int)(R+dy*mid+.5); p[i].sc=(int)(R+dx*mid+.5);
        p[i].dr=dy>.4?-1:dy<-.4?1:0;
        p[i].dc=(dy>.4 || dy<-.4)?0:(dx>0?-1:1);
    }
    roundNo++;
    roundOver=gameOver=0;
    deadline=time(NULL)+n*60;
    snprintf(message,sizeof message,"Round %d started! Collect letters and bring them home.",roundNo);
}

static int can_enter(int i,int r,int c) {
    if (r<0||r>=N||c<0||c>=N||board[r][c]=='_'||board[r][c]=='#') return 0;
    if (player_at(r,c)>=0) return 0;
    int home=board[r][c]-'0';
    if (board[r][c]!='.' && home!=i)
        for (int k=0;k<4;k++)
            if (k!=i && k!=home && p[k].on && board[p[k].r][p[k].c]==board[r][c]) return 0;
    return 1;
}

static int target(int i) {
    if (!p[i].on || board[p[i].r][p[i].c]!='.') return -1;
    for (int v=0;v<4;v++) {
        if (v==i||!p[v].on||board[p[v].r][p[v].c]!='.'||time(NULL)<p[v].stun) continue;
        int dr=p[v].r-p[i].r, dc=p[v].c-p[i].c;
        if (abs(dr)+abs(dc)>2) continue;
        if (abs(dr)==2 || abs(dc)==2) {
            if (board[p[i].r+dr/2][p[i].c+dc/2]=='#') continue;
        } else if (dr&&dc&&board[p[i].r][p[v].c]=='#'&&board[p[v].r][p[i].c]=='#') continue;
        return v;
    }
    return -1;
}

static void attack(int i) {
    int v=target(i);
    if (v<0) { snprintf(message,sizeof message,"Player %c attacked, but no opponent was in range.",'A'+i); return; }
    if (p[v].carry>=0) drop[p[v].r][p[v].c][p[v].carry]++;
    p[v].carry=-1;
    p[v].stun=time(NULL)+2;
    snprintf(message,sizeof message,"Player %c hit Player %c! They are stunned briefly.",'A'+i,'A'+v);
}

static void snatch(int i) {
    if (p[i].carry>=0) { snprintf(message,sizeof message,"Player %c is already carrying a letter.",'A'+i); return; }
    for (int j=0;j<4;j++) if (drop[p[i].r][p[i].c][j]) {
        drop[p[i].r][p[i].c][j]--; p[i].carry=j;
        snprintf(message,sizeof message,"Player %c picked up a dropped %c letter.",'A'+i,'A'+j); return;
    }
    if (board[p[i].r][p[i].c]!='.') {
        int j=board[p[i].r][p[i].c]-'0';
        if (j!=i && p[j].box>0) {
            p[j].box--; p[i].carry=j;
            snprintf(message,sizeof message,"Player %c snatched a letter from Player %c's base.",'A'+i,'A'+j); return;
        }
    }
    snprintf(message,sizeof message,"Nothing to snatch here, Player %c.",'A'+i);
}

static void finish_round(int winner) {
    int best=-1, second=-1;
    for (int i=0;i<4;i++) if (p[i].on) {
        if (best<0||p[i].score>p[best].score) { second=best; best=i; }
        else if (second<0||p[i].score>p[second].score) second=i;
    }
    roundOver=1;
    if (best<0) { gameOver=1; snprintf(message,sizeof message,"Game ended."); return; }
    if (winner>=0) snprintf(message,sizeof message,"Player %c wins! Final score: %d.",'A'+winner,p[winner].score);
    else if (second>=0 && p[best].score==p[second].score) snprintf(message,sizeof message,"Time up! It is a draw at %d letters.",p[best].score);
    else snprintf(message,sizeof message,"Time up! Player %c wins with %d letters.",'A'+best,p[best].score);
    gameOver=1;
}

static void act(int i,char key) {
    if (i<0||i>=4||!p[i].on||roundOver||joined<totalPlayers||time(NULL)<p[i].stun) return;
    int dr=(key=='s')-(key=='w'), dc=(key=='d')-(key=='a');
    if (dr||dc) {
        p[i].dr=dr; p[i].dc=dc;
        if (can_enter(i,p[i].r+dr,p[i].c+dc)) { p[i].r+=dr; p[i].c+=dc; }
    } else if (key=='q') snatch(i);
    else if (key=='r') attack(i);
    else return;
    if (p[i].carry>=0 && board[p[i].r][p[i].c]=='0'+i) {
        if (p[i].carry==i) p[i].box++;
        else { p[i].score++; got[i][p[i].carry]++; }
        snprintf(message,sizeof message,"Player %c delivered a letter! Score: %d/8.",'A'+i,p[i].score);
        p[i].carry=-1;
        if (p[i].score>=8) finish_round(i);
    }
}

static void state_line(char *out,size_t cap) {
    long left=joined<totalPlayers ? totalPlayers*60 : (long)(deadline-time(NULL));
    if (left<0) left=0;
    int n=snprintf(out,cap,"S|%d|%ld|%d|%d|%d|%s|",roundNo,left,joined,roundOver,gameOver,message);
    for (int r=0;r<N;r++) for (int c=0;c<N;c++) out[n++]=board[r][c];
    out[n++]='|';
    for (int i=0;i<4;i++) {
        n+=snprintf(out+n,cap-(size_t)n,"%d,%d,%d,%d,%d,%d,%d,%d,%d;",p[i].on,p[i].r,p[i].c,p[i].box,p[i].carry,p[i].score,p[i].stun>time(NULL),p[i].sr,p[i].sc);
    }
    out[n++]='|';
    for (int r=0;r<N;r++) for (int c=0;c<N;c++) {
        int any=0; for (int j=0;j<4;j++) any+=drop[r][c][j];
        out[n++]=any?'*':'.';
    }
    out[n++]='\n'; out[n]='\0';
}

/* Forward declarations: the host also renders and controls Player A. */
static int terminal_raw(void);
static void terminal_restore(void);
static int parse_state(char *,int *,int *,int *,int *,int *,char *,char *,char [4][128],char *);
static void draw_screen(int,int,int,int,int,int,const char *,const char *,char [4][128],const char *);

static void server_run(int port) {
    char line[BUF_SIZE], map[N*N+1], drops[N*N+1], players[4][128]={{0}};
    char msg[200];
    int round=0,secs=0,jn=0,over=0,game=0;
    socket_t server=socket(AF_INET,SOCK_STREAM,0);
    if (server==INVALID_SOCKET) { fprintf(stderr,"Could not create server socket.\n"); return; }
    int yes=1;
    setsockopt(server,SOL_SOCKET,SO_REUSEADDR,(const char*)&yes,sizeof yes);
    struct sockaddr_in addr; memset(&addr,0,sizeof addr);
    addr.sin_family=AF_INET; addr.sin_port=htons((unsigned short)port); addr.sin_addr.s_addr=htonl(INADDR_ANY);
    if (bind(server,(struct sockaddr*)&addr,sizeof addr)==SOCKET_ERROR||listen(server,8)==SOCKET_ERROR) {
        fprintf(stderr,"Cannot bind port %d. Is another server using it?\n",port); CLOSESOCK(server); return;
    }
    set_nonblocking(server);
    /* Player A is the server keyboard. Remote clients occupy B, C and D. */
    joined=1;
    terminal_raw();
#ifdef _WIN32
    HANDLE hout=GetStdHandle(STD_OUTPUT_HANDLE); DWORD om;
    if(GetConsoleMode(hout,&om))SetConsoleMode(hout,om|ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#endif
    snprintf(message,sizeof message,"Host is Player A. Waiting for %d remote player(s).",totalPlayers-1);
    printf("Server running on port %d. You are Player A.\n",port);
    for (;;) {
        fd_set rd; FD_ZERO(&rd); FD_SET(server,&rd);
        socket_t maxfd=server;
        for (int i=1;i<totalPlayers;i++) if (peers[i]!=INVALID_SOCKET) { FD_SET(peers[i],&rd); if(peers[i]>maxfd)maxfd=peers[i]; }
#ifndef _WIN32
        FD_SET(STDIN_FILENO,&rd);
#endif
        struct timeval tv={0,35000};
#ifdef _WIN32
        select(0,&rd,NULL,NULL,&tv);
        while(_kbhit()) {
            int k=_getch();
            if(k==0||k==224){_getch();continue;}
            if(k==27){terminal_restore();goto server_done;}
            if(k>='A'&&k<='Z')k+=32;
            if(k=='w'||k=='a'||k=='s'||k=='d'||k=='q'||k=='r')act(0,(char)k);
        }
#else
        if(select(maxfd+1,&rd,NULL,NULL,&tv)>0 && FD_ISSET(STDIN_FILENO,&rd)) {
            char k;
            if(read(STDIN_FILENO,&k,1)>0) {
                if(k==27){terminal_restore();goto server_done;}
                if(k>='A'&&k<='Z')k=(char)(k+32);
                if(k=='w'||k=='a'||k=='s'||k=='d'||k=='q'||k=='r')act(0,k);
            }
        }
#endif
        if (FD_ISSET(server,&rd)) {
            socket_t s=accept(server,NULL,NULL);
            if (s!=INVALID_SOCKET) {
                int slot=-1; for(int i=1;i<totalPlayers;i++)if(peers[i]==INVALID_SOCKET){slot=i;break;}
                if(slot<0) { const char *full="E|Server is full.\n"; send_all(s,full,strlen(full)); CLOSESOCK(s); }
                else {
                    peers[slot]=s; peerSlot[slot]=slot; p[slot].on=1;
                    char welcome[32]; snprintf(welcome,sizeof welcome,"I|%d|%d\n",slot,totalPlayers); send_all(s,welcome,strlen(welcome));
                    joined++;
                    snprintf(message,sizeof message,"Player %c connected (%d/%d).",'A'+slot,joined,totalPlayers);
                    if(joined==totalPlayers) { deadline=time(NULL)+totalPlayers*60; snprintf(message,sizeof message,"All players connected. GO!"); }
                }
            }
        }
        for(int i=1;i<totalPlayers;i++) if(peers[i]!=INVALID_SOCKET && FD_ISSET(peers[i],&rd)) {
            char keys[64]; int gotn=recv(peers[i],keys,sizeof keys,0);
            if(gotn<=0) {
                CLOSESOCK(peers[i]); peers[i]=INVALID_SOCKET;
                snprintf(message,sizeof message,"Player %c disconnected.",'A'+i);
            } else for(int k=0;k<gotn;k++) act(i,keys[k]);
        }
        if(joined==totalPlayers&&!roundOver&&time(NULL)>=deadline) finish_round(-1);
        state_line(line,sizeof line);
        {
            char copy[BUF_SIZE]; snprintf(copy,sizeof copy,"%s",line);
            if(parse_state(copy,&round,&secs,&jn,&over,&game,msg,map,players,drops))
                draw_screen(0,round,secs,jn,over,game,msg,map,players,drops);
        }
        for(int i=1;i<totalPlayers;i++) if(peers[i]!=INVALID_SOCKET) {
            if(!send_all(peers[i],line,strlen(line))) { CLOSESOCK(peers[i]); peers[i]=INVALID_SOCKET; snprintf(message,sizeof message,"Player %c connection lost.",'A'+i); }
        }
        if(gameOver) {
            static time_t ended=0;
            if(!ended) ended=time(NULL);
            if(time(NULL)-ended>=12) break;
        }
    }
    terminal_restore();
server_done:
    for(int i=1;i<4;i++)if(peers[i]!=INVALID_SOCKET)CLOSESOCK(peers[i]);
    CLOSESOCK(server);
}

#ifndef _WIN32
static struct termios old_term;
static int term_active=0;
static void terminal_restore(void) { if(term_active) tcsetattr(STDIN_FILENO,TCSANOW,&old_term); term_active=0; }
static int terminal_raw(void) {
    struct termios t;
    if(!isatty(STDIN_FILENO)||tcgetattr(STDIN_FILENO,&old_term)<0)return 0;
    t=old_term; t.c_lflag &= (tcflag_t)~(ICANON|ECHO); t.c_cc[VMIN]=0; t.c_cc[VTIME]=0;
    if(tcsetattr(STDIN_FILENO,TCSANOW,&t)<0)return 0;
    term_active=1; atexit(terminal_restore); return 1;
}
#else
static DWORD old_mode;
static int terminal_raw(void) {
    HANDLE h=GetStdHandle(STD_INPUT_HANDLE); DWORD mode;
    if(!GetConsoleMode(h,&mode))return 0;
    old_mode=mode; SetConsoleMode(h,mode & ~(ENABLE_LINE_INPUT|ENABLE_ECHO_INPUT)); return 1;
}
static void terminal_restore(void) { SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE),old_mode); }
#endif

static int parse_state(char *line,int *round,int *secs,int *joinedOut,int *over,int *game,char *msg,char *map,char players[4][128],char *drops) {
    char *save=NULL;
    char *tok=strtok_r(line,"|",&save); if(!tok||strcmp(tok,"S"))return 0;
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0; *round=atoi(tok);
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0; *secs=atoi(tok);
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0; *joinedOut=atoi(tok);
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0; *over=atoi(tok);
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0; *game=atoi(tok);
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0; snprintf(msg,200,"%s",tok);
    tok=strtok_r(NULL,"|",&save); if(!tok||strlen(tok)<N*N)return 0; memcpy(map,tok,N*N); map[N*N]='\0';
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0;
    char *ps=NULL; for(int i=0;i<4;i++){char *v=strtok_r(i?NULL:tok,";",&ps); if(!v)break;snprintf(players[i],128,"%s",v);}
    tok=strtok_r(NULL,"|",&save); if(!tok)return 0; memcpy(drops,tok,N*N); drops[N*N]='\0';
    return 1;
}

static void draw_screen(int id,int round,int secs,int joinedNow,int over,int game,const char *msg,const char *map,char players[4][128],const char *drops) {
    int on[4]={0},rr[4]={0},cc[4]={0},box[4]={0},carry[4]={-1,-1,-1,-1},score[4]={0},stun[4]={0};
    for(int i=0;i<4;i++) sscanf(players[i],"%d,%d,%d,%d,%d,%d,%d",&on[i],&rr[i],&cc[i],&box[i],&carry[i],&score[i],&stun[i]);
    printf("\033[H\033[2J");
    printf("TERMINAL CAPTURE GAME   Round %d     Time %02d:%02d     Players %d/%d%s\n",round,secs/60,secs%60,joinedNow,totalPlayers,game?"     [FINISHED]":"");
    printf("--------------------------------------------------------------------------------\n");
    for(int r=0;r<N;r++) {
        for(int c=0;c<N;c++) {
            char ch=map[r*N+c];
            int who=-1;
            for(int i=0;i<4;i++)if(on[i]&&rr[i]==r&&cc[i]==c){who=i;break;}
            if(who>=0) ch=(char)('A'+who);
            else if(drops[r*N+c]=='*') ch='*';
            else if(ch>='0'&&ch<='3') ch=(char)('a'+ch-'0');
            else if(ch=='_') ch=' ';
            putchar(ch); putchar(' ');
        }
        putchar('\n');
    }
    printf("--------------------------------------------------------------------------------\n");
    for(int i=0;i<4;i++) if(on[i]) printf("%c: score %d/8 | base letters %d | carrying %c%s\n",'A'+i,score[i],box[i],carry[i]<0?'-':'A'+carry[i],stun[i]?" | STUNNED":"");
    printf("\nYou are Player %c.  W/A/S/D move | Q snatch | R attack | ESC quit\n",'A'+id);
    if(over) printf("\n*** %s ***\n",msg);
    else printf("\n%s\n",msg);
    fflush(stdout);
}

static void client_run(const char *host,int port) {
    socket_t s=socket(AF_INET,SOCK_STREAM,0);
    if(s==INVALID_SOCKET){fprintf(stderr,"Socket creation failed.\n");return;}
    struct sockaddr_in a; memset(&a,0,sizeof a); a.sin_family=AF_INET; a.sin_port=htons((unsigned short)port);
    if(inet_pton(AF_INET,host,&a.sin_addr)!=1){fprintf(stderr,"Use a numeric IPv4 address, e.g. 192.168.1.20\n");CLOSESOCK(s);return;}
    if(connect(s,(struct sockaddr*)&a,sizeof a)==SOCKET_ERROR){fprintf(stderr,"Could not connect to %s:%d\n",host,port);CLOSESOCK(s);return;}
    char input[BUF_SIZE], map[N*N+1], drops[N*N+1], players[4][128]={{0}};
    int id=-1,used=0,round=0,secs=0,jn=0,over=0,game=0;
    char msg[200]="Connected. Waiting for server...";
    printf("Connected. Waiting for player assignment...\n");
    /* Welcome is a short line, followed by state lines. */
    while(id<0) {
        int n=recv(s,input,sizeof input-1,0); if(n<=0){fprintf(stderr,"Server closed connection.\n");CLOSESOCK(s);return;}
        input[n]='\0'; char *w=strstr(input,"I|");
        if(w) { id=atoi(w+2); char *sep=strchr(w+2, '|'); if(sep) totalPlayers=atoi(sep+1); }
        if(strstr(input,"E|")){fprintf(stderr,"%s\n",input+2);CLOSESOCK(s);return;}
        if(id<0) { /* server sends welcome immediately; wait briefly */ }
    }
    terminal_raw();
#ifdef _WIN32
    HANDLE hout=GetStdHandle(STD_OUTPUT_HANDLE); DWORD om; if(GetConsoleMode(hout,&om))SetConsoleMode(hout,om|ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#endif
    set_nonblocking(s);
    for(;;) {
#ifdef _WIN32
        while(_kbhit()) {
            int k=_getch(); if(k==0||k==224){_getch();continue;}
            k=(k>='A'&&k<='Z')?k+32:k;
            if(k==27){terminal_restore();CLOSESOCK(s);return;}
            if(k=='w'||k=='a'||k=='s'||k=='d'||k=='q'||k=='r'){char c=(char)k;send(s,&c,1,0);}
        }
#else
        fd_set rd; FD_ZERO(&rd); FD_SET(STDIN_FILENO,&rd); struct timeval z={0,0};
        if(select(STDIN_FILENO+1,&rd,NULL,NULL,&z)>0) {
            char k; if(read(STDIN_FILENO,&k,1)>0) {
                if(k==27){terminal_restore();CLOSESOCK(s);return;}
                if(k>='A'&&k<='Z')k=(char)(k+32);
                if(k=='w'||k=='a'||k=='s'||k=='d'||k=='q'||k=='r')send(s,&k,1,0);
            }
        }
#endif
        for(;;) {
            int n=recv(s,input+used,(int)sizeof(input)-used-1,0);
            if(n>0) used+=n;
            else if(n==0){terminal_restore();fprintf(stderr,"\nServer disconnected.\n");CLOSESOCK(s);return;}
            else {int e=SOCKERR(); if(!WOULD_BLOCK(e)){terminal_restore();fprintf(stderr,"\nNetwork error.\n");CLOSESOCK(s);return;} break;}
            input[used]='\0';
            char *nl;
            while((nl=strchr(input,'\n'))!=NULL) {
                *nl='\0';
                if(input[0]=='S') {
                    char copy[BUF_SIZE];snprintf(copy,sizeof copy,"%s",input);
                    if(parse_state(copy,&round,&secs,&jn,&over,&game,msg,map,players,drops))
                        draw_screen(id,round,secs,jn,over,game,msg,map,players,drops);
                }
                int remain=used-(int)(nl-input)-1;
                memmove(input,nl+1,(size_t)remain); used=remain; input[used]='\0';
            }
            if(used>=(int)sizeof(input)-2)used=0;
        }
#ifdef _WIN32
        Sleep(35);
#else
        struct timespec ts={0,35000000}; nanosleep(&ts,NULL);
#endif
        if(game) { /* leave final board displayed */ }
    }
}
/* ================= RAYLIB GRAPHICAL CLIENT ================= */
#undef Rectangle
#undef CloseWindow
#undef ShowCursor
#undef LoadImage
#undef DrawText
#undef PlaySound
#include "raylib.h"

static void draw_raylib_screen(int id, int round, int secs, int joinedNow, int over, int game,
                               const char *msg, const char *map, char players[4][128], const char *drops) {
    int on[4] = {0}, rr[4] = {0}, cc[4] = {0}, box[4] = {0}, carry[4] = {-1, -1, -1, -1}, score[4] = {0}, stun[4] = {0};
    for (int i = 0; i < 4; i++) {
        sscanf(players[i], "%d,%d,%d,%d,%d,%d,%d", &on[i], &rr[i], &cc[i], &box[i], &carry[i], &score[i], &stun[i]);
    }

    Color pColors[4] = { RED, BLUE, GREEN, ORANGE };
    int tile = 26;
    int offX = 20, offY = 55;

    BeginDrawing();
    ClearBackground((Color){ 24, 26, 33, 255 });

    /* Top HUD Bar */
    DrawText(TextFormat("ROUND %d  |  TIME %02d:%02d  |  PLAYERS %d/%d",
             round, secs / 60, secs % 60, joinedNow, totalPlayers), 20, 18, 20, RAYWHITE);
    DrawText(TextFormat("YOU: PLAYER %c", 'A' + id), 510, 18, 20, pColors[id]);

    /* 25x25 Arena Grid */
    for (int r = 0; r < N; r++) {
        for (int c = 0; c < N; c++) {
            int x = offX + c * tile;
            int y = offY + r * tile;
            char ch = map[r * N + c];

            if (ch == '_') continue; /* Outside circular arena */

            if (ch == '#') {
                DrawRectangle(x, y, tile - 1, tile - 1, (Color){ 90, 95, 110, 255 });
            } else if (ch >= '0' && ch <= '3') {
                int owner = ch - '0';
                DrawRectangle(x, y, tile - 1, tile - 1, Fade(pColors[owner], 0.35f));
                DrawRectangleLines(x, y, tile - 1, tile - 1, pColors[owner]);
            } else {
                DrawRectangle(x, y, tile - 1, tile - 1, (Color){ 42, 46, 56, 255 });
            }

            /* Dropped Letters */
            if (drops[r * N + c] == '*') {
                DrawRectangle(x + 7, y + 7, tile - 15, tile - 15, GOLD);
                DrawRectangleLines(x + 7, y + 7, tile - 15, tile - 15, WHITE);
            }
        }
    }

    /* Draw Players */
    for (int i = 0; i < 4; i++) {
        if (!on[i]) continue;
        int cx = offX + cc[i] * tile + tile / 2;
        int cy = offY + rr[i] * tile + tile / 2;

        if (stun[i]) {
            DrawCircleLines(cx, cy, tile * 0.44f, YELLOW);
            DrawCircle(cx, cy, tile * 0.35f, Fade(pColors[i], 0.4f));
        } else {
            DrawCircle(cx, cy, tile * 0.40f, pColors[i]);
            DrawCircleLines(cx, cy, tile * 0.40f, WHITE);
        }

        /* Player Letter Label */
        char label[2] = { (char)('A' + i), '\0' };
        DrawText(label, cx - 5, cy - 7, 15, WHITE);

        /* Carrying Indicator Badge */
        if (carry[i] >= 0) {
            DrawCircle(cx + 8, cy - 8, 6, pColors[carry[i]]);
            DrawCircleLines(cx + 8, cy - 8, 6, WHITE);
        }
    }

    /* Right Side Scoreboard & Controls */
    int sideX = offX + N * tile + 25;
    DrawText("SCOREBOARD", sideX, 55, 20, LIGHTGRAY);
    for (int i = 0; i < 4; i++) {
        if (!on[i]) continue;
        int py = 90 + i * 75;
        DrawRectangle(sideX, py, 230, 62, (Color){ 34, 38, 48, 255 });
        DrawRectangle(sideX, py, 8, 62, pColors[i]);
        DrawText(TextFormat("Player %c %s", 'A' + i, stun[i] ? "(STUNNED)" : ""), sideX + 18, py + 8, 18, pColors[i]);
        DrawText(TextFormat("Score: %d/8  |  Box: %d", score[i], box[i]), sideX + 18, py + 32, 16, RAYWHITE);
    }

    DrawText("CONTROLS", sideX, 410, 18, LIGHTGRAY);
    DrawText("W A S D : Move", sideX, 438, 16, GRAY);
    DrawText("Q : Snatch Letter", sideX, 462, 16, GRAY);
    DrawText("R : Attack / Stun", sideX, 486, 16, GRAY);
    DrawText("ESC : Quit", sideX, 510, 16, GRAY);

    /* Bottom Status Banner */
    DrawRectangle(20, offY + N * tile + 12, 900, 36, over ? MAROON : (Color){ 34, 38, 48, 255 });
    DrawText(msg, 32, offY + N * tile + 20, 18, WHITE);

    EndDrawing();
}

static void client_run(const char *host, int port) {
    socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) { fprintf(stderr, "Socket creation failed.\n"); return; }

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) {
        fprintf(stderr, "Use a numeric IPv4 address, e.g. 127.0.0.1\n");
        CLOSESOCK(s); return;
    }

    if (connect(s, (struct sockaddr *)&a, sizeof a) == SOCKET_ERROR) {
        fprintf(stderr, "Could not connect to %s:%d\n", host, port);
        CLOSESOCK(s); return;
    }

    char input[BUF_SIZE], map[N * N + 1], drops[N * N + 1], players[4][128] = {{0}};
    memset(map, '.', N * N); map[N * N] = '\0';
    memset(drops, '.', N * N); drops[N * N] = '\0';

    int id = -1, used = 0, round = 0, secs = 0, jn = 0, over = 0, game = 0;
    char msg[200] = "Connected. Waiting for player assignment...";

    while (id < 0) {
        int n = recv(s, input, sizeof input - 1, 0);
        if (n <= 0) { fprintf(stderr, "Server closed connection.\n"); CLOSESOCK(s); return; }
        input[n] = '\0';
        char *w = strstr(input, "I|");
        if (w) {
            id = atoi(w + 2);
            char *sep = strchr(w + 2, '|');
            if (sep) totalPlayers = atoi(sep + 1);
        }
        if (strstr(input, "E|")) {
            fprintf(stderr, "%s\n", input + 2);
            CLOSESOCK(s); return;
        }
    }

    set_nonblocking(s);
    InitWindow(940, 760, "Capture Game - Raylib Client");
    SetTargetFPS(60);

    while (!WindowShouldClose()) {
        /* Send Keyboard Controls */
        char key = 0;
        if (IsKeyPressed(KEY_W) || IsKeyPressed(KEY_UP))    key = 'w';
        if (IsKeyPressed(KEY_S) || IsKeyPressed(KEY_DOWN))  key = 's';
        if (IsKeyPressed(KEY_A) || IsKeyPressed(KEY_LEFT))  key = 'a';
        if (IsKeyPressed(KEY_D) || IsKeyPressed(KEY_RIGHT)) key = 'd';
        if (IsKeyPressed(KEY_Q)) key = 'q';
        if (IsKeyPressed(KEY_R)) key = 'r';
        if (key != 0) send(s, &key, 1, 0);

        /* Receive Server State Updates */
        for (;;) {
            int n = recv(s, input + used, (int)sizeof(input) - used - 1, 0);
            if (n > 0) used += n;
            else if (n == 0) { snprintf(msg, sizeof msg, "Server disconnected."); break; }
            else {
                int e = SOCKERR();
                if (!WOULD_BLOCK(e)) snprintf(msg, sizeof msg, "Network error.");
                break;
            }
        }

        input[used] = '\0';
        char *nl;
        while ((nl = strchr(input, '\n')) != NULL) {
            *nl = '\0';
            if (input[0] == 'S') {
                char copy[BUF_SIZE];
                snprintf(copy, sizeof copy, "%s", input);
                parse_state(copy, &round, &secs, &jn, &over, &game, msg, map, players, drops);
            }
            int remain = used - (int)(nl - input) - 1;
            memmove(input, nl + 1, (size_t)remain);
            used = remain;
            input[used] = '\0';
        }
        if (used >= (int)sizeof(input) - 2) used = 0;

        draw_raylib_screen(id, round, secs, jn, over, game, msg, map, players, drops);
    }

    CloseWindow();
    CLOSESOCK(s);
}
int main(int argc,char **argv) {
    if(!net_init()){fprintf(stderr,"Network initialization failed.\n");return 1;}
    if(argc<2 || (strcmp(argv[1],"server")&&strcmp(argv[1],"client"))) {
        printf("Usage:\n  %s server [port]\n  %s client <server-ip> [port]\n",argv[0],argv[0]);
        net_cleanup();return 0;
    }
    int port=argc>=4?atoi(argv[3]):(argc>=3&&strcmp(argv[1],"server")==0?atoi(argv[2]):PORT_DEFAULT);
    if(port<1||port>65535)port=PORT_DEFAULT;
    if(strcmp(argv[1],"server")==0) {
        char buf[32]; int n;
        do {printf("Number of players (2-4): ");fflush(stdout);if(!fgets(buf,sizeof buf,stdin)){net_cleanup();return 1;}n=atoi(buf);}while(n<2||n>4);
        totalPlayers=n;
        for(int i=0;i<4;i++){p[i].on=i<n;p[i].carry=-1;p[i].box=8;}
        start_round();
        snprintf(message,sizeof message,"Waiting for players: 0/%d connected.",totalPlayers);
        server_run(port);
    } else {
        if(argc<3){fprintf(stderr,"Client requires server IP: %s client <server-ip> [port]\n",argv[0]);net_cleanup();return 1;}
        client_run(argv[2],port);
    }
    net_cleanup();return 0;
}
