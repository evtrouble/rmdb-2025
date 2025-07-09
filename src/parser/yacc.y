%{
#include "ast.h"
#include "yacc.tab.h"
#include <iostream>
#include <memory>
#include <cstring>
#include <cmath>
#include <sstream>
#include <iomanip>

// 浮点数精度常量
const int FLOAT_PRECISION = 6;
const float FLOAT_PRECISION_MULTIPLIER = std::pow(10, FLOAT_PRECISION);

int yylex(YYSTYPE *yylval, YYLTYPE *yylloc);

void yyerror(YYLTYPE *locp, const char* s) {
    //std::cerr << "Parser Error at line " << locp->first_line << " column " << locp->first_column << ": " << s << std::endl;
        std::string error_msg = "Parser Error at line " + std::to_string(locp->first_line) +
                           " column " + std::to_string(locp->first_column) + ": " + s + "\n";
    std::cerr << error_msg;

    // 将错误信息保存到全局变量中，以便后续传递给客户端
    extern char *g_error_msg;
    if (g_error_msg != nullptr) {
        strcpy(g_error_msg, error_msg.c_str());
    }
}

using namespace ast;
%}



// 定义YYSTYPE为struct而不是union，以支持非平凡的构造函数
%code requires {
    #include "ast.h"
}

%define api.value.type {ast::SemValue}

// request a pure (reentrant) parser
%define api.pure full
// enable location in error handler
%locations
// enable verbose syntax error message
%define parse.error verbose

// keywords
%token SHOW TABLES CREATE TABLE DROP DESC INSERT INTO VALUES DELETE FROM ASC ORDER GROUP BY HAVING LIMIT
WHERE UPDATE SET SELECT INT CHAR FLOAT DATETIME INDEX AND SEMI JOIN ON IN NOT EXIT HELP DIV EXPLAIN
TXN_BEGIN TXN_COMMIT TXN_ABORT TXN_ROLLBACK ORDER_BY ENABLE_NESTLOOP ENABLE_SORTMERGE STATIC_CHECKPOINT
SUM COUNT MAX MIN AVG AS LOAD
// non-keywords
%token LEQ NEQ GEQ T_EOF
%token OUTPUT_FILE OFF


// type-specific tokens - 现在YYSTYPE直接是ast::SemValue
%token IDENTIFIER VALUE_STRING VALUE_PATH
%token VALUE_INT
%token VALUE_FLOAT
%token VALUE_BOOL

// specify types for non-terminal symbol - 现在YYSTYPE直接是ast::SemValue
%type stmt dbStmt ddl dml txnStmt setStmt io_stmt
%type field
%type fieldList
%type type
%type op
%type expr
%type value
%type valueList
%type tbName colName ALIAS fileName
%type colNameList
%type col aggCol
%type colList selector opt_groupby_clause
%type setClause
%type setClauses
%type condition
%type whereClause optWhereClause opt_having_clause optJoinClause
%type order_clause opt_order_clause
%type opt_limit_clause
%type opt_asc_desc
%type set_knob_type
%type order_item
%type tableList
%%
start:
        stmt ';'
    {
        parse_tree = $1.sv_node;
        YYACCEPT;
    }
    |   HELP
    {
        parse_tree = std::make_shared<Help>();
        YYACCEPT;
    }
    |   EXIT
    {
        parse_tree = nullptr;
        YYACCEPT;
    }
    |   T_EOF
    {
        parse_tree = nullptr;
        YYACCEPT;
    }
    |  io_stmt
    {
        parse_tree = $1.sv_node;
        YYACCEPT;
    }
    ;

stmt:
        dbStmt
    |   ddl
    |   dml
    |   txnStmt
    |   setStmt
    |   EXPLAIN dml
    {
        $$.sv_node = std::make_shared<ExplainStmt>(std::move($2.sv_node));
    }
    ;

txnStmt:
        TXN_BEGIN
    {
        $$.sv_node = std::make_shared<TxnBegin>();
    }
    |   TXN_COMMIT
    {
        $$.sv_node = std::make_shared<TxnCommit>();
    }
    |   TXN_ABORT
    {
        $$.sv_node = std::make_shared<TxnAbort>();
    }
    | TXN_ROLLBACK
    {
        $$.sv_node = std::make_shared<TxnRollback>();
    }
    ;

dbStmt:
        SHOW TABLES
    {
        $$.sv_node = std::make_shared<ShowTables>();
    }
    |   LOAD fileName INTO tbName
    {
        $$.sv_node = std::make_shared<LoadStmt>(std::move($2.sv_str), std::move($4.sv_str));
    }
    ;

setStmt:
        SET set_knob_type '=' VALUE_BOOL
    {
        $$.sv_node = std::make_shared<SetStmt>($2.sv_setKnobType, $4.sv_bool);  // 修正参数访问
    }
    ;
io_stmt:
        SET OUTPUT_FILE ON
    {
        $$.sv_node = std::make_shared<IoEnable>(true);
    }
    |   SET OUTPUT_FILE OFF
    {
        $$.sv_node = std::make_shared<IoEnable>(false);
    }
    ;
ddl:
        CREATE TABLE tbName '(' fieldList ')'
    {
        $$.sv_node = std::make_shared<CreateTable>(std::move($3.sv_str), std::move($5.sv_fields));
    }
    |   DROP TABLE tbName
    {
        $$.sv_node = std::make_shared<DropTable>(std::move($3.sv_str));
    }
    |   DESC tbName
    {
        $$.sv_node = std::make_shared<DescTable>(std::move($2.sv_str));
    }
    |   CREATE INDEX tbName '(' colNameList ')'
    {
        $$.sv_node = std::make_shared<CreateIndex>(std::move($3.sv_str), std::move($5.sv_strs));
    }
    |   DROP INDEX tbName '(' colNameList ')'
    {
        $$.sv_node = std::make_shared<DropIndex>(std::move($3.sv_str), std::move($5.sv_strs));
    }
    |   SHOW INDEX FROM tbName
    {
        $$.sv_node = std::make_shared<ShowIndex>(std::move($4.sv_str));
    }
    |   CREATE STATIC_CHECKPOINT
    {
        $$.sv_node = std::make_shared<CreateStaticCheckpoint>();
    }
    ;

dml:
        INSERT INTO tbName VALUES '(' valueList ')'
    {
        $$.sv_node = std::make_shared<InsertStmt>(std::move($3.sv_str), std::move($6.sv_vals));
    }
    |   DELETE FROM tbName optWhereClause
    {
        $$.sv_node = std::make_shared<DeleteStmt>(std::move($3.sv_str), std::move($4.sv_conds));
    }
    |   UPDATE tbName SET setClauses optWhereClause
    {
        $$.sv_node = std::make_shared<UpdateStmt>(std::move($2.sv_str), std::move($4.sv_set_clauses), std::move($5.sv_conds));
    }
    |   SELECT selector FROM tableList optWhereClause opt_groupby_clause opt_having_clause opt_order_clause opt_limit_clause
    {
        // 创建 SelectStmt
        $$.sv_node = std::make_shared<SelectStmt>(
            std::move($2.sv_cols),      // 选择的列
            std::move($4.sv_table_list.tables),      // 表列表
            std::move($4.sv_table_list.jointree),    // 连接树
            std::move($5.sv_conds),             // where条件
            std::move($6.sv_cols),             // groupby
            std::move($7.sv_conds),             // having
            std::move($8.sv_orderby),             // order
            $9.sv_int,                        // limit (int，不需要move)
            std::move($4.sv_table_list.aliases)      // 表别名
        );
    }
    ;

fieldList:
        field
    {
        $$.sv_fields = std::vector<std::shared_ptr<Field>>{std::move($1.sv_field)};
    }
    |   fieldList ',' field
    {
        $$.sv_fields = std::move($1.sv_fields);
        $$.sv_fields.emplace_back(std::move($3.sv_field));
    }
    ;

colNameList:
        colName
    {
        $$.sv_strs = std::vector<std::string>{std::move($1.sv_str)}; // 使用 move
    }
    | colNameList ',' colName
    {
        $$.sv_strs = std::move($1.sv_strs);
        $$.sv_strs.emplace_back(std::move($3.sv_str)); // 使用 move
    }
    ;

field:
        colName type
    {
        $$.sv_field = std::make_shared<ColDef>(std::move($1.sv_str), std::move($2.sv_type_len));
    }
    ;

type:
        INT
    {
        $$.sv_type_len = std::make_shared<TypeLen>(SV_TYPE_INT, sizeof(int));
    }
    |   CHAR '(' VALUE_INT ')'
    {
        $$.sv_type_len = std::make_shared<TypeLen>(SV_TYPE_STRING, $3.sv_int);
    }
    |   FLOAT
    {
        $$.sv_type_len = std::make_shared<TypeLen>(SV_TYPE_FLOAT, sizeof(float));
    }
    |   DATETIME
    {
        $$.sv_type_len = std::make_shared<TypeLen>(SV_TYPE_DATETIME, 19);
    }
    ;

valueList:
        value
    {
        $$.sv_vals = std::vector<std::shared_ptr<Value>>{std::move($1.sv_val)}; // 使用 move
    }
    |   valueList ',' value
    {
        $$.sv_vals = std::move($1.sv_vals);
        $$.sv_vals.emplace_back(std::move($3.sv_val)); // 使用 move
    }
    ;

value:
        VALUE_INT
    {
        $$.sv_val = std::make_shared<IntLit>($1.sv_int);
    }
    |   VALUE_FLOAT
    {
        // 浮点数在词法分析阶段已经进行了精度处理
        $$.sv_val = std::make_shared<FloatLit>($1.sv_float);
    }
    |   VALUE_STRING
    {
        $$.sv_val = std::make_shared<StringLit>(std::move($1.sv_str));
    }
    |   VALUE_BOOL
    {
        $$.sv_val = std::make_shared<BoolLit>($1.sv_bool);
    }
    ;

condition:
        col op expr
    {
        $$.sv_cond = std::make_shared<BinaryExpr>(std::move($1.sv_col), $2.sv_comp_op, std::move($3.sv_expr));
    }
    ;


optWhereClause:
        /* epsilon */ { /* ignore*/ }
    |   WHERE whereClause
    {
        $$.sv_conds = std::move($2.sv_conds);
    }
    ;

optJoinClause:
        /* epsilon */ { /* ignore*/ }
    |   ON whereClause
    {
        $$.sv_conds = std::move($2.sv_conds);
    }
    ;

opt_having_clause:
    /* epsilon */ { /* ignore*/ }
    |   HAVING whereClause
    {
        $$.sv_conds = std::move($2.sv_conds);
    }
    ;

whereClause:
        condition
    {
        $$.sv_conds = std::vector<std::shared_ptr<BinaryExpr>>{std::move($1.sv_cond)}; // 使用 move
    }
    |   whereClause AND condition
    {
        $$.sv_conds = std::move($1.sv_conds);
        $$.sv_conds.emplace_back(std::move($3.sv_cond)); // 使用 move
    }
    ;


col:
        tbName '.' colName
    {
        $$.sv_col = std::make_shared<Col>(std::move($1.sv_str), std::move($3.sv_str));
    }
    |   colName
    {
        $$.sv_col = std::make_shared<Col>("", std::move($1.sv_str));
    }
    |   colName AS ALIAS
    {
        $$.sv_col = std::make_shared<Col>("", std::move($1.sv_str));
        $$.sv_col->alias = std::move($3.sv_str);
    }
    |   aggCol AS ALIAS
    {
        $$.sv_col = std::move($1.sv_col);
        $$.sv_col->alias = std::move($3.sv_str);
    }
    ;

aggCol:
    SUM '(' col ')'
{
    $$.sv_col = std::make_shared<Col>(std::move($3.sv_col->tab_name), std::move($3.sv_col->col_name), AggFuncType::SUM);
}
    |   MIN '(' col ')'
    {
        // 优化后
        $$.sv_col = std::make_shared<Col>(std::move($3.sv_col->tab_name), std::move($3.sv_col->col_name), AggFuncType::MIN);
    }
    |   MAX '(' col ')'
    {
        $$.sv_col = std::make_shared<Col>(std::move($3.sv_col->tab_name), std::move($3.sv_col->col_name), AggFuncType::MAX);
    }
    |   AVG '(' col ')'
    {
        $$.sv_col = std::make_shared<Col>(std::move($3.sv_col->tab_name), std::move($3.sv_col->col_name), AggFuncType::AVG);
    }
    |   COUNT '(' col ')'
    {
        $$.sv_col = std::make_shared<Col>(std::move($3.sv_col->tab_name), std::move($3.sv_col->col_name), AggFuncType::COUNT);
    }
    |   COUNT '(' '*' ')'
    {
        $$.sv_col = std::make_shared<Col>("", "*", AggFuncType::COUNT);
    }
    ;

colList:
        col
    {
        $$.sv_cols = std::vector<std::shared_ptr<Col>>{std::move($1.sv_col)}; // 使用 move
    }
    |   colList ',' col
    {
        $$.sv_cols = std::move($1.sv_cols);
        $$.sv_cols.emplace_back(std::move($3.sv_col)); // 使用 move
    }
    ;

op:
        '='
    {
        $$.sv_comp_op = SV_OP_EQ;
    }
    |   '<'
    {
        $$.sv_comp_op = SV_OP_LT;
    }
    |   '>'
    {
        $$.sv_comp_op = SV_OP_GT;
    }
    |   NEQ
    {
        $$.sv_comp_op = SV_OP_NE;
    }
    |   LEQ
    {
        $$.sv_comp_op = SV_OP_LE;
    }
    |   GEQ
    {
        $$.sv_comp_op = SV_OP_GE;
    }
    |   IN
    {
	    $$.sv_comp_op = SV_OP_IN;
    }
    |   NOT IN
    {
    	$$.sv_comp_op = SV_OP_NOT_IN;
    }
    ;

expr:
        value
    {
        $$.sv_expr = std::static_pointer_cast<Expr>($1.sv_val);
    }
    |   col
    {
        $$.sv_expr = std::static_pointer_cast<Expr>($1.sv_col);
    }
    ;

setClauses:
        setClause
    {
        $$.sv_set_clauses = std::vector<std::shared_ptr<SetClause>>{std::move($1.sv_set_clause)}; // 使用 move
    }
    |   setClauses ',' setClause
    {
        $$.sv_set_clauses = std::move($1.sv_set_clauses);
        $$.sv_set_clauses.emplace_back(std::move($3.sv_set_clause)); // 使用 move
    }
    ;

setClause:
        colName '=' value
    {
        $$.sv_set_clause = std::make_shared<SetClause>(std::move($1.sv_str), std::move($3.sv_val), UpdateOp::ASSINGMENT);
    }
    |   colName '=' colName value
    {
        $$.sv_set_clause = std::make_shared<SetClause>($1.sv_str, $4.sv_val, UpdateOp::SELF_ADD);
    }
    |   colName '=' colName '+' value  // 修复：移除多余的参数
    {
        $$.sv_set_clause = std::make_shared<SetClause>(std::move($1.sv_str), std::move($5.sv_val), UpdateOp::SELF_ADD);
    }
    |   colName '=' colName '-' value
    {
        $$.sv_set_clause = std::make_shared<SetClause>(std::move($1.sv_str), std::move($5.sv_val), UpdateOp::SELF_SUB);
    }
    |   colName '=' colName '*' value
    {
        $$.sv_set_clause = std::make_shared<SetClause>(std::move($1.sv_str), std::move($5.sv_val), UpdateOp::SELF_MUT);
    }
    |   colName '=' colName DIV value
    {
        $$.sv_set_clause = std::make_shared<SetClause>(std::move($1.sv_str), std::move($5.sv_val), UpdateOp::SELF_DIV);
    }
    ;

selector:
        '*'
    {
        $$ = {};
    }
    |   colList
    ;

tableList:
        tbName
    {
        $$.sv_table_list.tables = {std::move($1.sv_str)}; // 使用 move
        $$.sv_table_list.aliases = {""};
        $$.sv_table_list.jointree = {};
    }
    |   tbName ALIAS
    {
        $$.sv_table_list.tables = {std::move($1.sv_str)}; // 使用 move
        $$.sv_table_list.aliases = {std::move($2.sv_str)}; // 使用 move
        $$.sv_table_list.jointree = {};
    }
    |   tableList ',' tbName
    {
        $$.sv_table_list.tables = std::move($1.sv_table_list.tables); // 使用 move
        $$.sv_table_list.aliases = std::move($1.sv_table_list.aliases); // 使用 move
        $$.sv_table_list.tables.emplace_back(std::move($3.sv_str)); // 使用 move
        $$.sv_table_list.aliases.emplace_back("");
        $$.sv_table_list.jointree = std::move($1.sv_table_list.jointree); // 使用 move
    }
    |   tableList ',' tbName ALIAS
    {
        $$.sv_table_list.tables = std::move($1.sv_table_list.tables);     // 使用 move
        $$.sv_table_list.aliases = std::move($1.sv_table_list.aliases);   // 使用 move
        $$.sv_table_list.tables.emplace_back(std::move($3.sv_str)); // 使用 move
        $$.sv_table_list.aliases.emplace_back(std::move($4.sv_str)); // 使用 move
        $$.sv_table_list.jointree = std::move($1.sv_table_list.jointree);  // 使用 move
    }
    |   tableList JOIN tbName optJoinClause
    {
        auto join_expr = std::make_shared<JoinExpr>(
            std::move($1.sv_table_list.tables.back()),  // left
            std::move($3.sv_str),                // right
            std::move($4.sv_conds),                // conds
            INNER_JOIN,                   // type
            "",                           // left_alias
            ""                            // right_alias
        );
        $$.sv_table_list.tables = std::move($1.sv_table_list.tables);
        $$.sv_table_list.aliases = std::move($1.sv_table_list.aliases);
        $$.sv_table_list.tables.emplace_back(std::move($3.sv_str));
        $$.sv_table_list.aliases.emplace_back("");
        $$.sv_table_list.jointree = std::move($1.sv_table_list.jointree);
        $$.sv_table_list.jointree.emplace_back(std::move(join_expr));
    }
    |   tableList JOIN tbName ALIAS optJoinClause
    {
        auto join_expr = std::make_shared<JoinExpr>(
            std::move($1.sv_table_list.tables.back()),  // left
            std::move($3.sv_str),                // right
            std::move($5.sv_conds),                // conds
            INNER_JOIN,                   // type
            "",                           // left_alias
            std::move($4.sv_str)                 // right_alias
        );
        $$.sv_table_list.tables = std::move($1.sv_table_list.tables);
        $$.sv_table_list.aliases = std::move($1.sv_table_list.aliases);
        $$.sv_table_list.tables.emplace_back(std::move($3.sv_str));
        $$.sv_table_list.aliases.emplace_back(std::move($4.sv_str));
        $$.sv_table_list.jointree = std::move($1.sv_table_list.jointree);
        $$.sv_table_list.jointree.emplace_back(std::move(join_expr));
    }
    |   tableList SEMI JOIN tbName optJoinClause
    {
        auto join_expr = std::make_shared<JoinExpr>(
            std::move($1.sv_table_list.tables.back()),  // left
            std::move($4.sv_str),                // right
            std::move($5.sv_conds),                // conds
            SEMI_JOIN,                    // type
            "",                           // left_alias
            ""                            // right_alias
        );
        $$.sv_table_list.tables = std::move($1.sv_table_list.tables);
        $$.sv_table_list.aliases = std::move($1.sv_table_list.aliases);
        $$.sv_table_list.tables.emplace_back(std::move($4.sv_str));
        $$.sv_table_list.aliases.emplace_back("");
        $$.sv_table_list.jointree = std::move($1.sv_table_list.jointree);
        $$.sv_table_list.jointree.emplace_back(std::move(join_expr));
    }
    |   tableList SEMI JOIN tbName ALIAS optJoinClause
    {
        auto join_expr = std::make_shared<JoinExpr>(
            std::move($1.sv_table_list.tables.back()),  // left
            std::move($4.sv_str),                // right
            std::move($6.sv_conds),                // conds
            SEMI_JOIN,                    // type
            "",                           // left_alias
            std::move($5.sv_str)                 // right_alias
        );
        $$.sv_table_list.tables = std::move($1.sv_table_list.tables);
        $$.sv_table_list.aliases = std::move($1.sv_table_list.aliases);
        $$.sv_table_list.tables.emplace_back(std::move($4.sv_str));
        $$.sv_table_list.aliases.emplace_back(std::move($5.sv_str));
        $$.sv_table_list.jointree = std::move($1.sv_table_list.jointree);
        $$.sv_table_list.jointree.emplace_back(std::move(join_expr));
    }
    ;

opt_order_clause:
    ORDER BY order_clause
    {
        $$.sv_orderby = std::move($3.sv_orderby);
    }
    |   /* epsilon */ { /* ignore*/ }
    ;

opt_limit_clause:
    LIMIT VALUE_INT
    {
        $$.sv_int = $2.sv_int;
    }
    |   /* epsilon */
    {
        $$.sv_int = -1;
    }
    ;

opt_groupby_clause:
    GROUP BY colList
    {
        $$.sv_cols = std::move($3.sv_cols);
    }
    |   /* epsilon */ { /* ignore*/ }
    ;

order_clause:
      order_item
    {
        $$.sv_orderby = std::make_shared<OrderBy>(std::move($1.sv_order_item.first), $1.sv_order_item.second);
    }
    |   order_clause ',' order_item
    {
        $1.sv_orderby->addItem(std::move($3.sv_order_item.first), $3.sv_order_item.second);
        $$.sv_orderby = std::move($1.sv_orderby);  // 使用 move
    }
    ;

order_item:
      col opt_asc_desc
    {
        $$.sv_order_item = std::make_pair(std::move($1.sv_col), $2.sv_orderby_dir);
    }
    ;

opt_asc_desc:
    ASC          { $$.sv_orderby_dir = OrderBy_ASC;     }
    |  DESC      { $$.sv_orderby_dir = OrderBy_DESC;    }
    |       { $$.sv_orderby_dir = OrderBy_DEFAULT; }
    ;

set_knob_type:
    ENABLE_NESTLOOP { $$.sv_setKnobType = ast::SetKnobType::EnableNestLoop; }
    |   ENABLE_SORTMERGE { $$.sv_setKnobType = ast::SetKnobType::EnableSortMerge; }
    ;

tbName: IDENTIFIER;

colName: IDENTIFIER;

ALIAS: IDENTIFIER;
fileName: VALUE_PATH;



%%